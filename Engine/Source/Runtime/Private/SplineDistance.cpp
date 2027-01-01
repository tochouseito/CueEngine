#include <Runtime/Components/SplineComponent.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

#include <Math/Curves.h>
#include <Math/VectorOperations.h>
#include <Runtime/Components/TransformComponent.h>

namespace cue
{
namespace
{
using cubicControls = std::array<math::double3, 4>;

/// @brief 長い経路でも短い区間を積算できるよう、制御点の差分から倍精度で扱う
math::double3 widen(math::float3 a_value) noexcept
{
    return {a_value.x, a_value.y, a_value.z};
}

/// @brief 弦と制御多角形で弧長を挟み、曲がりの大きな部分だけを二分する
template <typename F>
void subdivide(const cubicControls &a_p, float a_start, float a_end, unsigned a_depth, const F &a_append)
{
    const double first = math::length(a_p[1] - a_p[0]);
    const double middle = math::length(a_p[2] - a_p[1]);
    const double last = math::length(a_p[3] - a_p[2]);
    const double polygon = first + middle + last;
    if (polygon == 0.0)
    {
        return;
    }
    const double chord = math::length(a_p[3] - a_p[0]);
    // 弧長の上下限の差を 0.01% 以内にする。折り返しで微分が消えても分割を有限に保つ
    constexpr double k_relativeGap = 1.0e-4;
    constexpr unsigned k_maxDepth = 16;
    // 区間内の速度差が大きいと、小さな距離誤差でも急カーブの接線がずれる。
    // 微分の制御ベクトルの長さに平均の 10% を超える差があれば、ほぼ直線になるまで細分する
    constexpr double k_speedSpread = 0.1;
    const auto [shortest, longest] = std::minmax({first, middle, last});
    const bool uneven = longest - shortest > (polygon / 3.0) * k_speedSpread;
    const double tolerance = uneven ? k_relativeGap * k_relativeGap : k_relativeGap;
    if (polygon - chord <= polygon * tolerance || a_depth == k_maxDepth)
    {
        // 3 辺の長さを累積した 1 次元 Bézier は単調増加する。直線上で速度だけが変わる場合も再現できる
        a_append(a_start, a_end, (polygon + chord) * 0.5, 3.0 * first / polygon, 3.0 * last / polygon);
        return;
    }

    // de Casteljau 法で元の曲線を保ったまま前半・後半の制御点を求める
    const auto ab = (a_p[0] + a_p[1]) * 0.5;
    const auto bc = (a_p[1] + a_p[2]) * 0.5;
    const auto cd = (a_p[2] + a_p[3]) * 0.5;
    const auto abc = (ab + bc) * 0.5;
    const auto bcd = (bc + cd) * 0.5;
    const auto center = (abc + bcd) * 0.5;
    const float mid = (a_start + a_end) * 0.5f;
    subdivide({a_p[0], ab, abc, center}, a_start, mid, a_depth + 1, a_append);
    subdivide({center, bcd, cd, a_p[3]}, mid, a_end, a_depth + 1, a_append);
}

/// @brief 単調な距離曲線を反転する。端点の速度が 0 でも微分値で割らずに収束させる
double invert_distance(double a_fraction, double a_startSlope, double a_endSlope) noexcept
{
    if (a_fraction <= 0.0 || a_fraction >= 1.0 || (a_startSlope == 1.0 && a_endSlope == 1.0))
    {
        return a_fraction;
    }
    // 最後に返す float の仮数精度まで二分する
    double low = 0.0;
    double high = 1.0;
    for (unsigned i = 0; i < 24; ++i)
    {
        const double mid = (low + high) * 0.5;
        const double distance = math::hermite(0.0, a_startSlope, 1.0, a_endSlope, mid);
        if (distance < a_fraction)
        {
            low = mid;
        }
        else
        {
            high = mid;
        }
    }
    return (low + high) * 0.5;
}
} // namespace

Result<const SplineComponent::distanceTable *> SplineComponent::distance_table(
    const TransformComponent *a_transform) const
{
    using tableResult = Result<const distanceTable *>;
    if (m_points.size() < 2)
    {
        return tableResult::failure({ErrorCategory::InvalidState, "SplineComponent.empty"});
    }

    // 平行移動は距離に影響しない。親の非均一 Scale と子の回転で生じるせん断は残す
    auto linear = a_transform ? a_transform->world_matrix() : math::float4x4::identity();
    linear.values[3] = {0, 0, 0, 1};
    auto &table = a_transform ? m_worldDistances : m_localDistances;
    if (!table.empty() && (!a_transform || linear == m_worldLinear))
    {
        return tableResult::success(&table);
    }

    math::double4x4 matrix;
    for (std::size_t row = 0; row < 3; ++row)
    {
        for (std::size_t column = 0; column < 3; ++column)
        {
            matrix.values[row][column] = linear.values[row][column];
        }
    }
    try
    {
        distanceTable candidate;
        candidate.reserve(segment_count());
        double total = 0.0;
        for (std::size_t segment = 0; segment < segment_count(); ++segment)
        {
            const auto &start = m_points[segment];
            const auto &end = m_points[segment + 1 == m_points.size() ? 0 : segment + 1];
            // 各区間の始点を原点とし、位置差とハンドルに同じ線形変換を適用する
            auto delta = math::transform_direction(widen(end.position) - widen(start.position), matrix);
            if (!delta.has_value())
            {
                return tableResult::failure(*delta.try_error());
            }
            const auto offset = delta.take_value();
            const double segmentStart = total;
            const double startSeconds = candidate.empty() ? 0.0 : candidate.back().endSeconds;
            const auto append = [&](float a_start, float a_end, double a_length, double a_out, double a_in)
            {
                // 重複点と Scale で潰れた区間を飛ばし、逆引き時の分母を必ず正にする
                const double next = total + a_length;
                if (next > total)
                {
                    // 同じ区間の細分ごとに時刻を丸め直さず、区間始点からの距離で時刻を求める
                    const double seconds = startSeconds + (next - segmentStart) / start.speed;
                    candidate.push_back(
                        {next, seconds, segment, a_start, a_end, static_cast<float>(a_out), static_cast<float>(a_in)});
                    total = next;
                }
            };
            if (start.interpolation == SplineInterpolation::Linear)
            {
                append(0, 1, math::length(offset), 1, 1);
                continue;
            }

            // Hermite の端点微分を Bézier のハンドル長に変換して分割方法を共通化する
            const double scale = start.interpolation == SplineInterpolation::Hermite ? 1.0 / 3.0 : 1.0;
            auto outgoing = math::transform_direction(widen(start.outTangent) * scale, matrix);
            auto incoming = math::transform_direction(widen(end.inTangent) * scale, matrix);
            if (!outgoing.has_value() || !incoming.has_value())
            {
                return tableResult::failure(outgoing.has_value() ? *incoming.try_error() : *outgoing.try_error());
            }
            subdivide({math::double3{}, outgoing.take_value(), offset - incoming.take_value(), offset}, 0, 1, 0,
                      append);
        }
        if (candidate.empty())
        {
            // 全長 0 でも計算済みとして保持する
            candidate.push_back({});
        }
        table = std::move(candidate);
        if (a_transform)
        {
            m_worldLinear = linear;
        }
        return tableResult::success(&table);
    }
    catch (const std::bad_alloc &)
    {
        return tableResult::failure({ErrorCategory::PlatformFailure, "SplineComponent.distance_allocation"});
    }
    catch (const std::length_error &)
    {
        return tableResult::failure({ErrorCategory::InvalidArgument, "SplineComponent.distance_capacity"});
    }
}

std::uint64_t SplineTravel::crossings(double a_distance) const noexcept
{
    if (!(a_distance >= 0.0 && a_distance <= length) || length == 0.0)
    {
        return 0;
    }
    // 各周の通過 1 回に、最初と最後の端数部分だけを加減する
    return loops + (a_distance <= distance ? 1u : 0u) - (a_distance <= startDistance ? 1u : 0u);
}

Result<double> SplineComponent::time_at_distance(double a_distance, const TransformComponent *a_transform) const
{
    if (!std::isfinite(a_distance) || a_distance < 0)
    {
        return Result<double>::failure({ErrorCategory::InvalidArgument, "SplineComponent.start_distance"});
    }
    auto lookup = distance_table(a_transform);
    if (!lookup.has_value())
    {
        return Result<double>::failure(*lookup.try_error());
    }
    const auto &table = *lookup.take_value();
    if (m_motion.loop && table.back().endDistance > 0)
    {
        a_distance = std::fmod(a_distance, table.back().endDistance);
    }
    // 移動距離がゼロの区間は飛ばし、終点以降は最終時刻で停止する
    const auto entry = std::upper_bound(table.begin(), table.end(), a_distance,
                                        [](double a_value, const DistanceInterval &a_entry)
                                        { return a_value < a_entry.endDistance; });
    if (entry == table.end())
    {
        return Result<double>::success(table.back().endSeconds);
    }
    const double distance = entry == table.begin() ? 0.0 : (entry - 1)->endDistance;
    const double seconds = entry == table.begin() ? 0.0 : (entry - 1)->endSeconds;
    return Result<double>::success(
        std::lerp(seconds, entry->endSeconds, (a_distance - distance) / (entry->endDistance - distance)));
}

Result<SplineTravel> SplineComponent::travel(double a_fromSeconds, double a_toSeconds,
                                             const TransformComponent *a_transform) const
{
    using travelResult = Result<SplineTravel>;
    if (!std::isfinite(a_fromSeconds) || !std::isfinite(a_toSeconds) || a_fromSeconds < 0 ||
        a_toSeconds < a_fromSeconds)
    {
        return travelResult::failure({ErrorCategory::InvalidArgument, "SplineComponent.time"});
    }
    auto lookup = distance_table(a_transform);
    if (!lookup.has_value())
    {
        return travelResult::failure(*lookup.try_error());
    }
    const auto &table = *lookup.take_value();
    SplineTravel result;
    result.length = table.back().endDistance;
    result.duration = table.back().endSeconds;
    result.isFinished = result.duration == 0 || (!m_motion.loop && a_toSeconds >= result.duration);
    if (m_motion.loop && result.duration > 0)
    {
        // 倍精度で連続する整数を表せない範囲では通過回数を保証できない
        const auto splitTime = [&](double &a_seconds)
        {
            // 例えば 0.3 秒 / 0.1 秒は 3 より僅かに小さくなる。整数周の丸め誤差で一周遅らせない
            const double turns = a_seconds / result.duration;
            const double nearest = std::round(turns);
            const double tolerance = (std::min)(1e-8, std::numeric_limits<double>::epsilon() * 4 * turns);
            if (std::abs(turns - nearest) <= tolerance)
            {
                a_seconds = 0;
                return nearest;
            }
            const double whole = std::floor(turns);
            a_seconds = (std::max)(0.0, std::fma(-whole, result.duration, a_seconds));
            return whole;
        };
        const double last = splitTime(a_toSeconds);
        if (last >= 0x1p53)
        {
            return travelResult::failure({ErrorCategory::InvalidArgument, "SplineComponent.loop_count"});
        }
        const double first = splitTime(a_fromSeconds);
        result.loops = static_cast<std::uint64_t>(last - first);
    }
    // 区間を順番に進めず、両端を時間表で独立に逆引きする。長いフレームでも余剰時間を落とさない
    const auto distanceAt = [&](double a_time)
    {
        const auto entry =
            std::upper_bound(table.begin(), table.end(), a_time, [](double a_seconds, const DistanceInterval &a_entry)
                             { return a_seconds < a_entry.endSeconds; });
        if (entry == table.end())
        {
            return result.length;
        }
        const double start = entry == table.begin() ? 0.0 : (entry - 1)->endSeconds;
        const double distance = entry == table.begin() ? 0.0 : (entry - 1)->endDistance;
        return std::lerp(distance, entry->endDistance, (a_time - start) / (entry->endSeconds - start));
    };
    result.startDistance = distanceAt(a_fromSeconds);
    result.distance = distanceAt(a_toSeconds);
    // 閉路を一度だけ再生したときは最後の区間の接線で停止する
    auto sample = result.isFinished && result.length > 0
                      ? evaluate(table.back().segment, table.back().endT, a_transform)
                      : evaluate_distance(result.distance, a_transform);
    if (!sample.has_value())
    {
        return travelResult::failure(*sample.try_error());
    }
    result.sample = sample.take_value();
    return travelResult::success(result);
}

Result<double> SplineComponent::length(const TransformComponent *a_transform) const
{
    auto table = distance_table(a_transform);
    if (!table.has_value())
    {
        return Result<double>::failure(*table.try_error());
    }
    return Result<double>::success(table.take_value()->back().endDistance);
}

Result<SplineParameter> SplineComponent::parameter_at_distance(double a_distance,
                                                               const TransformComponent *a_transform) const
{
    if (!std::isfinite(a_distance))
    {
        return Result<SplineParameter>::failure({ErrorCategory::InvalidArgument, "SplineComponent.distance"});
    }
    auto lookup = distance_table(a_transform);
    if (!lookup.has_value())
    {
        return Result<SplineParameter>::failure(*lookup.try_error());
    }
    const auto &table = *lookup.take_value();
    const double total = table.back().endDistance;
    if (total == 0.0)
    {
        return Result<SplineParameter>::success({});
    }
    if (m_isClosed)
    {
        a_distance = std::fmod(a_distance, total);
        if (a_distance < 0.0)
        {
            a_distance += total;
        }
    }
    else
    {
        a_distance = std::clamp(a_distance, 0.0, total);
    }

    // 検索するのは距離表の 1 区間だけ。位置と接線は元の曲線を使って評価する
    const auto interval =
        std::upper_bound(table.begin(), table.end(), a_distance,
                         [](double a_value, const DistanceInterval &a_entry) { return a_value < a_entry.endDistance; });
    if (interval == table.end())
    {
        return Result<SplineParameter>::success({table.back().segment, table.back().endT});
    }
    const double start = interval == table.begin() ? 0.0 : (interval - 1)->endDistance;
    const double fraction = (a_distance - start) / (interval->endDistance - start);
    const double u = invert_distance(fraction, interval->startSlope, interval->endSlope);
    const auto t =
        static_cast<float>(std::lerp(static_cast<double>(interval->startT), static_cast<double>(interval->endT), u));
    return Result<SplineParameter>::success({interval->segment, t});
}

Result<SplineSample> SplineComponent::evaluate_distance(double a_distance, const TransformComponent *a_transform) const
{
    auto parameter = parameter_at_distance(a_distance, a_transform);
    if (!parameter.has_value())
    {
        return Result<SplineSample>::failure(*parameter.try_error());
    }
    const auto [segment, t] = parameter.take_value();
    return evaluate(segment, t, a_transform);
}
} // namespace cue

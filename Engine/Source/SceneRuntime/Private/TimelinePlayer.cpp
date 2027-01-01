#include <SceneRuntime/TimelinePlayer.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <utility>

namespace cue
{
namespace
{
// 極小の周長と巨大な差分を組み合わせても一度の更新で無制限に確保しない
constexpr std::size_t k_maxChanges = 1u << 20;

/// @brief 周回前の加算精度内で最も近い境界にそろえ、例えば 2.3 周の余りで 0.3 の発火を逃さない
double snap_boundary(double a_position, double a_length, double a_tolerance, std::span<const TimelineChange> a_forward)
{
    const auto after = std::ranges::lower_bound(a_forward, a_position, std::less{}, &TimelineChange::position);
    const double left = after == a_forward.begin() ? 0 : (after - 1)->position;
    const double right = after == a_forward.end() ? a_length : after->position;
    const double nearest = a_position - left < right - a_position ? left : right;
    return std::abs(a_position - nearest) <= a_tolerance ? nearest : a_position;
}
} // namespace

Result<TimelinePlayer> TimelinePlayer::create(const SceneTimeline &a_definition, const SplineMotion *a_motion)
{
    using result = Result<TimelinePlayer>;
    if (!std::isfinite(a_definition.length) || a_definition.length <= 0)
    {
        return result::failure({ErrorCategory::InvalidArgument, "Timeline.length"});
    }
    try
    {
        TimelinePlayer player;
        player.m_definition = a_definition;
        for (std::size_t track = 0; track < a_definition.tracks.size(); ++track)
        {
            const auto &events = a_definition.tracks[track].events;
            for (std::size_t event = 0; event < events.size(); ++event)
            {
                auto interval = a_definition.resolve_interval(events[event], a_motion);
                if (!interval.has_value())
                {
                    return result::failure(*interval.try_error());
                }
                const auto [start, end] = interval.take_value();
                if (start == end)
                {
                    player.m_forward.push_back({start, track, event, TimelineAction::Trigger});
                    continue;
                }
                player.m_ranges.push_back({{start, end}, track, event});
                player.m_forward.push_back({start, track, event, TimelineAction::Enter});
                player.m_forward.push_back({end, track, event, TimelineAction::Leave});
                // 逆順に読み返すと同位置の保存順まで反転するため、逆向きも安定ソートする
                player.m_reverse.push_back({start, track, event, TimelineAction::Leave});
                player.m_reverse.push_back({end, track, event, TimelineAction::Restore});
            }
        }
        if (player.m_forward.size() > k_maxChanges)
        {
            return result::failure({ErrorCategory::InvalidArgument, "Timeline.boundary_count"});
        }
        std::ranges::stable_sort(player.m_forward, std::less{}, &TimelineChange::position);
        std::ranges::stable_sort(player.m_reverse, std::greater{}, &TimelineChange::position);
        // 逆再生完了後の Play では始点の区間を終了してから同じ区間を開始する
        // 区間ごとに順方向索引が 2 件あるため、その場合も容量を超えない
        player.m_changes.reserve(player.m_forward.size());
        return result::success(std::move(player));
    }
    catch (...)
    {
        return result::failure({ErrorCategory::Fatal, "Timeline.create"});
    }
}

Result<void> TimelinePlayer::play(bool a_loop, double a_speed)
{
    auto changed = set_speed(a_speed);
    if (!changed.has_value())
    {
        return changed;
    }
    m_loop = a_loop;
    if (m_state == TimelineState::Stopped || m_state == TimelineState::Finished)
    {
        if (m_active != 0)
        {
            restore(m_position, true);
        }
        m_rounding = 0;
        m_position = a_speed < 0 ? m_definition.length : 0;
        m_positionScale = m_position;
        m_active = 0;
        if (a_speed >= 0)
        {
            for (const auto &boundary : m_forward)
            {
                if (boundary.position > 0)
                {
                    break;
                }
                m_changes.push_back(boundary);
                m_active += boundary.action == TimelineAction::Enter;
            }
        }
    }
    m_state = TimelineState::Playing;
    return Result<void>::success();
}

void TimelinePlayer::pause() noexcept
{
    m_changes.clear();
    if (m_state == TimelineState::Playing)
    {
        m_state = TimelineState::Paused;
    }
}

void TimelinePlayer::resume() noexcept
{
    m_changes.clear();
    if (m_state == TimelineState::Paused)
    {
        m_state = TimelineState::Playing;
    }
}

void TimelinePlayer::stop() noexcept
{
    restore(0, true);
    m_state = TimelineState::Stopped;
}

void TimelinePlayer::restore(double a_position, bool a_stop) noexcept
{
    m_changes.clear();
    m_active = 0;
    for (const auto &[interval, track, event] : m_ranges)
    {
        if (!a_stop && interval.start <= a_position && a_position < interval.end)
        {
            m_changes.push_back({a_position, track, event, TimelineAction::Restore});
            ++m_active;
        }
        else if (m_state != TimelineState::Stopped && interval.start <= m_position && m_position < interval.end)
        {
            m_changes.push_back({a_position, track, event, TimelineAction::Leave});
        }
    }
    m_position = a_position;
    m_rounding = 0;
    m_positionScale = a_position;
}

Result<void> TimelinePlayer::seek(double a_position)
{
    if (!std::isfinite(a_position) || a_position < 0 || a_position > m_definition.length)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Timeline.seek"});
    }
    restore(a_position, false);
    if (m_state != TimelineState::Playing)
    {
        m_state = TimelineState::Paused;
    }
    return Result<void>::success();
}

Result<void> TimelinePlayer::set_speed(double a_speed)
{
    if (!std::isfinite(a_speed))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Timeline.speed"});
    }
    m_changes.clear();
    m_speed = a_speed;
    return Result<void>::success();
}

Result<void> TimelinePlayer::cross(double a_position, double a_wraps, bool a_reverse)
{
    const auto &index = a_reverse ? m_reverse : m_forward;
    if (index.empty())
    {
        m_changes.clear();
        return Result<void>::success();
    }
    // 前進は (旧, 新]、逆進は (新, 旧] を降順でたどる。逆進で始点に着いた時点ではまだ区間内
    const auto cursor = [&](double a_at)
    {
        return a_reverse ? std::ranges::lower_bound(index, a_at, std::greater{}, &TimelineChange::position)
                         : std::ranges::upper_bound(index, a_at, std::less{}, &TimelineChange::position);
    };
    const auto from = cursor(m_position);
    const auto to = cursor(a_position);
    const auto firstEnd = a_wraps == 0 ? to : index.end();
    const auto first = static_cast<std::size_t>(firstEnd - from);
    const auto last = a_wraps == 0 ? 0u : static_cast<std::size_t>(to - index.begin());
    const auto full = (std::max)(0.0, a_wraps - 1);
    if (first + last > k_maxChanges || full > static_cast<double>((k_maxChanges - first - last) / index.size()))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Timeline.advance.change_count"});
    }
    const auto repeats = static_cast<std::size_t>(full);
    try
    {
        m_changes.reserve(first + last + repeats * index.size());
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::Fatal, "Timeline.advance.allocation"});
    }
    m_changes.clear();
    m_changes.insert(m_changes.end(), from, firstEnd);
    for (std::size_t iteration = 0; iteration < repeats; ++iteration)
    {
        m_changes.insert(m_changes.end(), index.begin(), index.end());
    }
    if (last != 0)
    {
        m_changes.insert(m_changes.end(), index.begin(), to);
    }
    for (const auto &change : m_changes)
    {
        if (change.action == TimelineAction::Leave)
        {
            --m_active;
        }
        else if (change.action != TimelineAction::Trigger)
        {
            ++m_active;
        }
    }
    return Result<void>::success();
}

Result<void> TimelinePlayer::advance(double a_delta)
{
    if (!std::isfinite(a_delta) || a_delta < 0)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Timeline.delta"});
    }
    if (m_state != TimelineState::Playing || a_delta == 0 || m_speed == 0)
    {
        m_changes.clear();
        return Result<void>::success();
    }
    // 補償加算で短い Tick の累積誤差を次回へ戻す。周回ごとの減算は行わない
    const double length = m_definition.length;
    const double step = a_delta * m_speed - m_rounding;
    const double sum = m_position + step;
    if (!std::isfinite(sum))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Timeline.advance.overflow"});
    }
    const bool reverse = m_speed < 0;
    // 端点に留まるだけの極小の移動を一周とみなさない。符号変更直後の補償値も考慮する
    const double target = reverse ? (std::min)(sum, m_position) : (std::max)(sum, m_position);
    // 逆進や周回で座標が小さくなっても、それ以前の桁で生じた加算と剰余の誤差は残る
    // 長い Timeline の冒頭では、まだ到達していない終端の大きさを許容幅に使わない
    const double scale = target < 0 && m_loop ? length : (std::min)(length, (std::max)(m_positionScale, target));
    const double tolerance =
        2 * std::numeric_limits<double>::epsilon() * (std::max)({std::abs(target), std::abs(step), scale});
    double next = std::clamp(target, 0.0, length);
    double wraps = 0;
    if (m_loop && (target > length || target < 0))
    {
        const double remainder = std::fmod(target, length);
        next = remainder < 0 ? remainder + length : remainder;
        wraps = std::round((target - next) / length);
    }
    const double snapped = snap_boundary(next, length, tolerance, m_forward);
    const bool rounded = snapped != next;
    next = snapped;
    if (m_loop && next == length && (!reverse || wraps < 0))
    {
        next = 0;
        ++wraps;
    }
    if (wraps == 0)
    {
        next = reverse ? (std::min)(next, m_position) : (std::max)(next, m_position);
    }
    const bool finished = !m_loop && (reverse ? next <= 0 : next >= length);
    auto crossed = cross(next, std::abs(wraps), reverse);
    if (!crossed.has_value())
    {
        return crossed;
    }
    m_rounding = finished || wraps != 0 || (rounded && next != m_position) ? 0 : (next - m_position) - step;
    m_positionScale = scale;
    m_position = next;
    if (finished)
    {
        m_state = TimelineState::Finished;
    }
    return Result<void>::success();
}
} // namespace cue

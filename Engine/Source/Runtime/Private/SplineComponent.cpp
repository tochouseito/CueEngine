#include <Runtime/Components/SplineComponent.h>

#include <array>
#include <cmath>
#include <utility>

#include <Math/Curves.h>
#include <Math/Matrix4x4.h>
#include <Math/VectorOperations.h>
#include <Runtime/Components/TransformComponent.h>

namespace cue
{
Result<void> SplineComponent::set_points(std::vector<SplineControlPoint> a_points, bool a_isClosed,
                                         SplineMotion a_motion)
{
    if (a_points.size() < 2)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "SplineComponent.point_count"});
    }
    // 開いた経路の末尾も、後から閉路にしたときに使う接線と補間方法まで検査する
    for (const auto &point : a_points)
    {
        if (!point.is_finite())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "SplineComponent.non_finite"});
        }
        if (!point.has_valid_speed())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "SplineComponent.speed"});
        }
        if (!point.has_valid_interpolation())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "SplineComponent.interpolation"});
        }
    }
    if (!a_motion.is_valid())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "SplineComponent.motion"});
    }
    m_points = std::move(a_points);
    m_motion = std::move(a_motion);
    m_isClosed = a_isClosed;
    // 同じ点数でも接線・補間方法・閉路の有無で距離が変わる
    m_localDistances.clear();
    m_worldDistances.clear();
    return Result<void>::success();
}

Result<SplineSample> SplineComponent::evaluate(std::size_t a_segment, float a_t,
                                               const TransformComponent *a_transform) const
{
    if (m_points.size() < 2)
    {
        return Result<SplineSample>::failure({ErrorCategory::InvalidState, "SplineComponent.empty"});
    }
    if (a_segment >= segment_count() || !std::isfinite(a_t) || a_t < 0.0f || a_t > 1.0f)
    {
        return Result<SplineSample>::failure({ErrorCategory::InvalidArgument, "SplineComponent.parameter"});
    }

    // 閉路の最終区間だけ、終点として先頭の制御点を使う
    const auto &start = m_points[a_segment];
    const auto &end = m_points[a_segment + 1 == m_points.size() ? 0 : a_segment + 1];
    SplineSample sample;
    if (start.interpolation == SplineInterpolation::Linear)
    {
        sample.position = math::lerp(start.position, end.position, a_t);
        sample.tangent = end.position - start.position;
    }
    else
    {
        auto outgoing = start.outTangent;
        auto incoming = end.inTangent;
        if (start.interpolation == SplineInterpolation::Bezier)
        {
            const std::array controls{start.position, start.position + outgoing, end.position - incoming, end.position};
            sample.position = math::cubic_bezier(controls, a_t);
            // 3 次 Bézier の端点微分はハンドルの 3 倍。両形式で同じ解析微分を使う
            outgoing = outgoing * 3.0f;
            incoming = incoming * 3.0f;
        }
        else
        {
            sample.position = math::hermite(start.position, outgoing, end.position, incoming, a_t);
        }
        sample.tangent = math::hermite_derivative(start.position, outgoing, end.position, incoming, a_t);

        // 端点で微分がゼロなら、制御多角形を端から見て最初に長さを持つ辺の向きを使う
        // 区間全体が一点の場合は、他の区間を探索せずゼロのまま返す
        if ((a_t == 0.0f || a_t == 1.0f) && sample.tangent == math::float3{})
        {
            sample.tangent = (end.position - start.position) * 3.0f - outgoing - incoming;
            if (sample.tangent == math::float3{})
            {
                sample.tangent = a_t == 0.0f ? incoming : outgoing;
            }
        }
    }
    if (!math::is_finite(sample.position) || !math::is_finite(sample.tangent))
    {
        return Result<SplineSample>::failure({ErrorCategory::InvalidArgument, "SplineComponent.overflow"});
    }

    if (a_transform)
    {
        // 親の非均一 Scale も接線の向きを変えるため、平行移動を除いた行列を掛けてから正規化する
        const auto &world = a_transform->world_matrix();
        auto position = math::transform_point(sample.position, world);
        if (!position.has_value())
        {
            return Result<SplineSample>::failure(*position.try_error());
        }
        auto tangent = math::transform_direction(sample.tangent, world);
        if (!tangent.has_value())
        {
            return Result<SplineSample>::failure(*tangent.try_error());
        }
        sample.position = position.take_value();
        sample.tangent = tangent.take_value();
    }
    if (sample.tangent != math::float3{})
    {
        auto direction = math::normalize(sample.tangent);
        if (!direction.has_value())
        {
            return Result<SplineSample>::failure(*direction.try_error());
        }
        sample.tangent = direction.take_value();
    }
    return Result<SplineSample>::success(sample);
}
} // namespace cue

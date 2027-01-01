#include <Runtime/CameraRailSystem.h>

#include <cmath>

#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/SplineComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

namespace cue
{
namespace
{
constexpr math::float3 k_forward{0, 0, -1};

/// @brief 前回の視線を最短回転で新しい方向へ運ぶ。鉛直通過時も固定の上方向から軸を作り直さない
[[nodiscard]] math::floatQuaternion track(math::floatQuaternion a_previous, math::float3 a_direction, bool a_first)
{
    auto desired = math::normalize(a_direction);
    if (!desired.has_value())
    {
        return a_previous;
    }

    auto origin = a_previous;
    const auto to = desired.take_value();
    if (a_first && to.x * to.x + to.z * to.z > 1e-8f)
    {
        // 開始時だけ水平を基準にする。経路の再設定で直前のバンクを新しいオフセットへ持ち込まない
        auto yaw = math::rotation_axis_angle(math::float3{0, 1, 0}, std::atan2(-to.x, -to.z));
        if (yaw.has_value())
        {
            origin = yaw.take_value();
        }
    }
    auto forward = math::rotate(origin, k_forward);
    if (!forward.has_value())
    {
        return a_previous;
    }
    auto from = forward.take_value();
    if (math::dot(from, to) < -0.9999f)
    {
        // 折り返しの回転軸が不定な場合は Camera 上軸周りに反転してから残りの角度を合わせる
        origin = origin * math::floatQuaternion{0, 1, 0, 0};
        from = -from;
    }
    const auto axis = math::cross(from, to);
    const math::floatQuaternion delta{axis.x, axis.y, axis.z, 1.0f + math::dot(from, to)};
    auto result = math::normalize(delta * origin);
    if (!result.has_value())
    {
        return a_previous;
    }
    const auto orientation = result.take_value();
    return math::dot(orientation, a_previous) < 0 ? -orientation : orientation;
}

/// @brief 参照先の破棄、無効化、該当 Component の削除は追従の一時停止として扱う
template <class T> [[nodiscard]] Result<const T *> active_component(World &a_world, EntityHandle a_handle)
{
    auto alive = a_world.is_alive(a_handle);
    if (!alive.has_value())
    {
        return Result<const T *>::failure(*alive.try_error());
    }
    if (!alive.take_value())
    {
        return Result<const T *>::success(nullptr);
    }
    auto active = a_world.is_active(a_handle);
    if (!active.has_value())
    {
        return Result<const T *>::failure(*active.try_error());
    }
    if (!active.take_value())
    {
        return Result<const T *>::success(nullptr);
    }
    auto component = a_world.find_component<const T>(a_handle);
    if (component.has_value() && *component.try_value() && !(*component.try_value())->is_active())
    {
        return Result<const T *>::success(nullptr);
    }
    return component;
}

/// @brief 距離表を共有して開始位置からの時刻を評価する。姿勢や注視には依存しない
[[nodiscard]] Result<SplineSample> advance(const SplineComponent &a_spline, const TransformComponent &a_transform,
                                           CameraRailPlayback &a_rail, double a_deltaSeconds)
{
    auto start = a_spline.time_at_distance(a_rail.settings.startDistance, &a_transform);
    if (!start.has_value())
    {
        return Result<SplineSample>::failure(*start.try_error());
    }
    a_rail.elapsedSeconds += a_deltaSeconds;
    const double time = start.take_value() + a_rail.elapsedSeconds * a_rail.settings.playbackSpeed;
    auto travel = a_spline.travel(time, time, &a_transform);
    if (!travel.has_value())
    {
        return Result<SplineSample>::failure(*travel.try_error());
    }
    return Result<SplineSample>::success(travel.try_value()->sample);
}

/// @brief 経路基準のオフセットを先に適用し、注視を優先した視線に毎回絶対量のロールを加える
[[nodiscard]] Result<math::floatTransform> pose(CameraRailPlayback &a_rail, const SplineSample &a_sample,
                                                math::floatQuaternion a_initial, const TransformComponent *a_target)
{
    using poseResult = Result<math::floatTransform>;
    const bool first = !a_rail.initialized;
    if (first)
    {
        auto rotation = math::normalize(a_initial);
        if (!rotation.has_value())
        {
            return poseResult::failure(*rotation.try_error());
        }
        a_rail.pathRotation = rotation.take_value();
        a_rail.aimRotation = a_rail.pathRotation;
        a_rail.initialized = true;
    }
    if (a_rail.settings.followTangent)
    {
        a_rail.pathRotation = track(a_rail.pathRotation, a_sample.tangent, first);
    }
    auto offset = math::rotate(a_rail.pathRotation, a_rail.settings.offset);
    if (!offset.has_value())
    {
        return poseResult::failure(*offset.try_error());
    }
    const auto position = a_sample.position + offset.take_value();
    if (!a_rail.lookAt)
    {
        a_rail.aimRotation = a_rail.pathRotation;
    }
    else if (a_target)
    {
        // 対象が消失した場合や Camera と重なる場合は直前の注視姿勢を保持する
        a_rail.aimRotation = track(a_rail.aimRotation, a_target->world_pose().position - position, first);
    }
    auto roll = math::rotation_axis_angle(k_forward, math::degrees_to_radians(a_rail.settings.rollDegrees));
    if (!roll.has_value())
    {
        return poseResult::failure(*roll.try_error());
    }
    return poseResult::success({position, a_rail.aimRotation * roll.take_value()});
}

/// @brief 親の拡縮を含めて位置を Local に戻し、回転からは親の回転だけを除く
[[nodiscard]] Result<void> set_pose(World &a_world, EntityHandle a_entity, TransformComponent &a_transform,
                                    math::floatTransform a_pose)
{
    auto parent = a_world.parent(a_entity);
    if (!parent.has_value())
    {
        return Result<void>::failure(*parent.try_error());
    }
    if (const auto handle = parent.take_value())
    {
        auto component = a_world.get_component<const TransformComponent>(*handle);
        if (!component.has_value())
        {
            return Result<void>::failure(*component.try_error());
        }
        const auto *transform = component.take_value();
        const auto base = transform->world_pose();
        auto linear = transform->world_matrix();
        linear.values[3][0] = linear.values[3][1] = linear.values[3][2] = 0;
        auto inverse = math::inverse(linear);
        if (!inverse.has_value())
        {
            // 親の Scale がゼロで位置が一意に定まらない間は Local を保持する
            return Result<void>::success();
        }
        auto position = math::transform_direction(a_pose.position - base.position, inverse.take_value());
        auto rotation = math::normalize(base.rotation);
        if (!position.has_value())
        {
            return Result<void>::failure(*position.try_error());
        }
        if (!rotation.has_value())
        {
            return Result<void>::failure(*rotation.try_error());
        }
        a_pose.position = position.take_value();
        a_pose.rotation = math::conjugate(rotation.take_value()) * a_pose.rotation;
    }
    a_pose.scale = a_transform.local().scale;
    return a_transform.set_local(a_pose);
}
} // namespace

WorldSystemDesc CameraRailSystem::describe() const
{
    WorldSystemDesc desc;
    desc.id = "CameraRail";
    desc.phase = WorldSystemPhase::PreUpdate;
    desc.access = WorldSystemAccess{WorldSystemAccess::types<SplineComponent>(),
                                    WorldSystemAccess::types<CameraComponent, TransformComponent>()};
    return desc;
}

Result<void> CameraRailSystem::initialize(World &a_world)
{
    return apply(a_world, 0.0, false);
}

Result<void> CameraRailSystem::update(World &a_world, const WorldUpdateContext &a_context)
{
    return apply(a_world, std::chrono::duration<double>(a_context.deltaTime).count(), true);
}

Result<void> CameraRailSystem::apply(World &a_world, double a_deltaSeconds, bool a_refresh)
{
    bool changed = false;
    auto result = a_world.for_each<CameraComponent, TransformComponent>(
        [&](EntityHandle a_entity, CameraComponent &a_camera, TransformComponent &a_transform) -> Result<void>
        {
            if (!a_camera.m_rail)
            {
                return Result<void>::success();
            }
            auto &rail = *a_camera.m_rail;
            auto spline = active_component<SplineComponent>(a_world, rail.spline);
            if (!spline.has_value())
            {
                return Result<void>::failure(*spline.try_error());
            }
            if (!*spline.try_value() || !(*spline.try_value())->segment_count())
            {
                return Result<void>::success();
            }
            auto path = active_component<TransformComponent>(a_world, rail.spline);
            if (!path.has_value())
            {
                return Result<void>::failure(*path.try_error());
            }
            if (!*path.try_value())
            {
                return Result<void>::success();
            }
            const TransformComponent *target = nullptr;
            if (rail.lookAt)
            {
                auto reference = active_component<TransformComponent>(a_world, *rail.lookAt);
                if (!reference.has_value())
                {
                    return Result<void>::failure(*reference.try_error());
                }
                target = reference.take_value();
            }
            auto sample = advance(*spline.take_value(), *path.take_value(), rail, a_deltaSeconds);
            if (!sample.has_value())
            {
                return Result<void>::failure(*sample.try_error());
            }
            auto evaluated = pose(rail, sample.take_value(), a_transform.world_pose().rotation, target);
            if (!evaluated.has_value())
            {
                return Result<void>::failure(*evaluated.try_error());
            }
            changed = true;
            return set_pose(a_world, a_entity, a_transform, evaluated.take_value());
        });
    // 初期化では World の確定処理が同期する。更新時は借用を終えてから後続 System に姿勢を公開する
    if (!result.has_value() || !changed || !a_refresh)
    {
        return result;
    }
    return a_world.refresh_world_transforms();
}
} // namespace cue

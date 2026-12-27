#include "GameAnimation.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <new>
#include <optional>
#include <utility>

#include <Foundation/CpuMemory.h>
#include <Physics/PhysicsSystem.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/PhysicsComponents.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <ScriptRuntime/ScriptSystem.h>

#include "SceneStreaming.h"

namespace cue
{
namespace
{
/// @brief ゲーム側へ移した Root の移動を一度だけ適用する。Kinematic は後続の Sweep が移動量を制約する
[[nodiscard]] Result<void> apply_root(World &a_world, EntityHandle a_entity, const SkinnedMeshData &a_skin,
                                      const AnimationPlaybackFrame &a_frame, double a_interval)
{
    auto transform = a_world.get_component<TransformComponent>(a_entity);
    auto body = a_world.find_component<const RigidBodyComponent>(a_entity);
    if (!transform.has_value() || !*transform.try_value() || !body.has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Animation.root_transform"});
    }
    if (*body.try_value() && (*body.try_value())->motion != RigidBodyMotion::Kinematic)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.root_requires_kinematic"});
    }
    auto delta = root_motion_delta(a_skin, a_frame, (std::max)(0.0, a_frame.elapsedSeconds - a_interval),
                                   a_frame.elapsedSeconds);
    if (!delta.has_value())
    {
        return Result<void>::failure(*delta.try_error());
    }
    auto pose = (*transform.try_value())->local();
    auto offset = delta.try_value()->position;
    offset = {offset.x * pose.scale.x, offset.y * pose.scale.y, offset.z * pose.scale.z};
    auto direction = math::rotate(pose.rotation, offset);
    auto rotation = math::normalize(pose.rotation * delta.try_value()->rotation);
    if (!direction.has_value() || !rotation.has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.root_orientation"});
    }
    pose.position = pose.position + *direction.try_value();
    pose.rotation = *rotation.try_value();
    return (*transform.try_value())->set_local(pose);
}
} // namespace

GameAnimation::GameAnimation(SceneStreaming *a_scenes, PhysicsSimulation &a_physics, ScriptSystem &a_scripts) noexcept
    : m_scenes(a_scenes), m_physics(&a_physics), m_scripts(&a_scripts)
{
}

WorldSystemDesc GameAnimation::describe() const
{
    WorldSystemDesc desc;
    desc.phase = WorldSystemPhase::PostUpdate;
    desc.id = "cue.animation";
    desc.before = {"cue.physics"};
    return desc;
}

Result<void> GameAnimation::update(World &a_world, const WorldUpdateContext &a_context)
{
    const auto seconds = (std::max)(std::chrono::duration<double>(a_context.deltaTime).count(), 0.0);
    m_hasFeet = false;
    // Script による Object の追加・削除は ECS 走査後に許可する。通知はこの Tick 内で完結する
    struct PendingMarker final
    {
        EntityHandle entity;
        AnimationMarker marker;
    };
    std::pmr::vector<PendingMarker> markers{cpu_memory_resource(CpuMemoryUse::Frame)};
    auto animated = a_world.for_each<MeshRendererComponent>([this, seconds, &markers, &a_world](EntityHandle a_entity,
                                                                                     MeshRendererComponent &a_mesh)
    {
        const auto before = a_mesh.animation();
        if (!before)
        {
            return Result<void>::success();
        }
        m_hasFeet |= before->playback.rig && before->playback.rig->ankles.has_value();
        const auto skeleton = before->motion.extractedRoot && m_scenes ? m_scenes->skin(a_mesh.mesh_id()) : nullptr;
        std::optional<Error> failure;
        std::optional<float> duration;
        if (a_mesh.needs_animation_duration())
        {
            if (m_scenes)
            {
                duration = m_scenes->clip_duration(a_mesh.mesh_id(), a_mesh.animation()->playback.clip);
            }
            if (!duration && !m_warnedMissingDuration)
            {
                m_scripts->warn("GameSession.animation: Clip の長さが不明なため、Exit Time または単発再生の完了を判定できません");
                m_warnedMissingDuration = true;
            }
        }
        std::optional<float> actionDuration;
        if (const auto action = a_mesh.action_clip(); action && m_scenes)
        {
            actionDuration = m_scenes->clip_duration(a_mesh.mesh_id(), *action);
        }
        bool valid = true;
        try
        {
            auto advanced = a_mesh.advance_animation(seconds, duration, [&](const AnimationPlayback &a_playback, double a_before,
                                                           double a_after, bool a_includeStart)
            {
                if (skeleton && a_playback.rig && a_playback.speed > 0.0f)
                {
                    const auto frame = a_mesh.animation();
                    if (frame && frame->playback.clip == a_playback.clip)
                    {
                        const auto interval = (a_after - a_before) / a_playback.speed;
                        auto moved = apply_root(a_world, a_entity, *skeleton, *frame, interval);
                        if (!moved.has_value())
                        {
                            failure = *moved.try_error();
                            return;
                        }
                    }
                }
                if (!a_mesh.has_animation_markers())
                {
                    return;
                }
                const auto length = m_scenes ? m_scenes->clip_duration(a_mesh.mesh_id(), a_playback.clip) : std::nullopt;
                if (!length)
                {
                    if (!m_warnedMissingDuration)
                    {
                        m_scripts->warn("GameSession.animation: Clip 長を取得できず、イベントを通知できません");
                        m_warnedMissingDuration = true;
                    }
                    return;
                }
                valid = valid && a_mesh.emit_animation_markers(a_playback, a_before, a_after, a_includeStart,
                                                                *length, [&](const AnimationMarker &a_marker)
                {
                    constexpr std::size_t k_maxMarkersPerTick = 65536;
                    if (markers.size() >= k_maxMarkersPerTick)
                    {
                        return false;
                    }
                    markers.push_back({a_entity, a_marker});
                    return true;
                });
            }, actionDuration);
            if (!advanced.has_value())
            {
                return advanced;
            }
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "GameSession.animation_markers"});
        }
        if (failure)
        {
            return Result<void>::failure(*failure);
        }
        if (!valid)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "GameSession.animation_marker_limit"});
        }
        return Result<void>::success();
    });
    if (!animated.has_value())
    {
        return animated;
    }
    for (const auto &[receiver, marker] : markers)
    {
        auto sent = m_scripts->dispatch_animation_event(a_world, receiver, marker.clip, marker.eventId);
        if (!sent.has_value())
        {
            return sent;
        }
    }

    return Result<void>::success();
}

Result<void> GameAnimation::ground_feet(World &a_world, double a_seconds)
{
    std::erase_if(m_samplers, [](const auto &a_entry) { return a_entry.second.owner.expired(); });
    if (!m_hasFeet || !m_scenes)
    {
        return Result<void>::success();
    }
    return a_world.for_each<MeshRendererComponent, const TransformComponent>(
        [&](EntityHandle a_entity, MeshRendererComponent &a_mesh, const TransformComponent &a_transform)
    {
        const auto frame = a_mesh.animation();
        if (!frame || !frame->playback.rig || !frame->playback.rig->ankles)
        {
            return Result<void>::success();
        }
        const auto skin = m_scenes->skin(a_mesh.mesh_id());
        if (!skin || frame->playback.clip >= skin->clips.size())
        {
            a_mesh.set_animation_feet({});
            return Result<void>::success();
        }
        const auto &rig = *frame->playback.rig;
        const auto &ankles = *rig.ankles;
        auto &sampler = m_samplers[skin.get()];
        if (!sampler.animation)
        {
            auto created = SkeletalAnimation::create(skin->joints, skin->clips);
            if (!created.has_value())
            {
                return Result<void>::failure(*created.try_error());
            }
            sampler.owner = skin;
            sampler.animation = created.take_value();
            sampler.pose.resize(skin->joints.size());
        }
        // 前フレームの接地結果を含まない合成姿勢で Ray の基準点を求める
        const auto &playback = frame->playback;
        const auto elapsed = frame->elapsedSeconds;
        const double position = playback.startSeconds + elapsed * playback.speed;
        const auto time = [&](std::size_t a_clip, double a_position, bool a_loop)
        {
            const double duration = skin->clips[a_clip].durationSeconds;
            return static_cast<float>(a_loop ? std::fmod(a_position, duration) : (std::min)(a_position, duration));
        };
        std::optional<AnimationTransitionSample> transition;
        if (playback.fromClip && *playback.fromClip < skin->clips.size() && elapsed < playback.transitionSeconds)
        {
            const auto old = frame->hasRuntimeTransition;
            const auto start = old ? frame->fromStartSeconds + elapsed * frame->fromSpeed : position;
            transition = AnimationTransitionSample{*playback.fromClip,
                time(*playback.fromClip, start, old ? frame->fromLoops : playback.isLooping),
                static_cast<float>(elapsed / playback.transitionSeconds)};
            if (frame->interruptedPose)
            {
                transition->interruptedPose = *frame->interruptedPose;
            }
        }
        auto motion = frame->motion;
        motion.feet.reset();
        const auto layers = playback.layers ? std::span<const AnimationLayer>(*playback.layers)
                                            : std::span<const AnimationLayer>{};
        auto sampled = sampler.animation->sample(playback.clip,
            time(playback.clip, position, playback.isLooping && elapsed > 0.0), sampler.pose, transition,
            layers, frame->layerOffsetSeconds + elapsed, motion);
        if (!sampled.has_value())
        {
            return sampled;
        }
        const auto &world = a_transform.world_matrix();
        auto inverse = math::inverse(world);
        if (!inverse.has_value())
        {
            a_mesh.set_animation_feet({});
            return Result<void>::success();
        }
        auto feet = std::make_shared<AnimationFeet>();
        const auto fade = rig.fadeSeconds > 0.0f ? (std::min)(1.0f, static_cast<float>(a_seconds / rig.fadeSeconds)) : 1.0f;
        for (std::size_t side = 0; side < ankles.size(); ++side)
        {
            auto &target = (*feet)[side];
            target.ankle = ankles[side];
            if (target.ankle >= sampler.pose.size())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.ankle_index"});
            }
            const auto &row = sampler.pose[target.ankle].values[3];
            auto point = math::transform_point({row[0], row[1], row[2]}, world);
            if (!point.has_value())
            {
                return Result<void>::failure(*point.try_error());
            }
            const auto center = *point.try_value();
            auto origin = center;
            origin.y += rig.stepHeight;
            auto hit = m_physics->raycast(a_world,
                {origin, {0.0f, -1.0f, 0.0f}, rig.stepHeight * 2.0f + rig.soleHeight, a_entity, false});
            if (!hit.has_value())
            {
                return Result<void>::failure(*hit.try_error());
            }
            if (frame->motion.feet && (*frame->motion.feet)[side].ankle == target.ankle)
            {
                target = (*frame->motion.feet)[side];
            }
            const auto &surface = *hit.try_value();
            if (!surface || surface->normal.y < std::cos(math::degrees_to_radians(rig.maxSlopeDegrees)) ||
                std::abs(surface->position.y + rig.soleHeight - center.y) > rig.stepHeight)
            {
                // 足が離れた場合は最後の補正量のまま重みだけを下げ、突然の跳ねを避ける
                target.weight = (std::max)(0.0f, target.weight - fade);
                continue;
            }
            auto offset = math::transform_direction({0.0f, surface->position.y + rig.soleHeight - center.y, 0.0f},
                                                    *inverse.try_value());
            auto orientation = world;
            orientation.values[3] = {0.0f, 0.0f, 0.0f, 1.0f};
            auto normal = math::transform_direction(surface->normal, math::transpose(orientation));
            if (!offset.has_value() || !normal.has_value())
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Animation.foot_target"});
            }
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                const auto factor = target.weight > 0.0f ? fade : 1.0f;
                target.offset[axis] = std::lerp(target.offset[axis], (*offset.try_value())[axis], factor);
                target.normal[axis] = std::lerp(target.normal[axis], (*normal.try_value())[axis], factor);
            }
            target.weight = (std::min)(1.0f, target.weight + fade);
        }
        a_mesh.set_animation_feet(std::move(feet));
        return Result<void>::success();
    });
}
} // namespace cue

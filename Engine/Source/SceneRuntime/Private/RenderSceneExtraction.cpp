#include <SceneRuntime/RenderSceneExtraction.h>

#include <new>
#include <utility>

#include <Assets/EffectAsset.h>
#include <Math/Projection.h>
#include <Math/Quaternion.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/DirectionalLightComponent.h>
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/Components/MaterialComponent.h>
#include <Runtime/Components/LineRendererComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/PointLightComponent.h>
#include <Runtime/Components/SpotLightComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Scene.h>
#include <Scene/SceneObjectKey.h>
#include <SceneRuntime/GameUiLayout.h>

namespace cue
{
std::optional<RenderEffectEmitter> sample_effect_emitter(const EffectEmitterDesc &a_emitter,
                                                        double a_age, std::size_t a_index, std::uint32_t a_seed)
{
    if (!a_emitter.node.isEnabled || a_emitter.node.kind != EffectNodeKind::Emitter ||
        (!a_emitter.playback.isLooping && a_age >= effect_playback_end(a_emitter.playback, a_emitter.lifetime)))
    {
        return std::nullopt;
    }
    RenderEffectEmitter emitter;
    emitter.ageSeconds = effect_playback_sample_age(a_emitter.playback, a_emitter.lifetime, a_age);
    emitter.lifetimeSeconds = a_emitter.lifetime;
    emitter.speed = a_emitter.speed;
    emitter.size = a_emitter.size;
    emitter.color = a_emitter.color;
    emitter.count = a_emitter.count;
    // 旧 Asset の最初の Seed を維持し、後続 Emitter の軌道を独立させる
    emitter.seed = a_seed + static_cast<std::uint32_t>(a_index) * 0x85ebca6bu;
    emitter.textureAssetId = a_emitter.textureAssetId;
    if (a_emitter.renderMode == EffectRenderMode::Mesh)
    {
        emitter.modelAssetId = a_emitter.modelAssetId;
    }
    emitter.materialAssetId = a_emitter.materialAssetId;
    emitter.playback = a_emitter.playback;
    emitter.blendMode = a_emitter.blendMode;
    emitter.renderMode = a_emitter.renderMode;
    emitter.motion = a_emitter.motion;
    emitter.particles = a_emitter.particles;
    emitter.advanced = a_emitter.advanced;
    return emitter;
}

Result<SceneRenderSnapshot> extract_render_scene(World &a_world, bool a_includeObjectIds, SceneCameraSource a_camera,
                                                std::optional<SceneInstanceHandle> a_selectionInstance,
                                                std::optional<EntityHandle> a_selectedCamera,
                                                const effectEmitterResolver &a_resolveEffect,
                                                const std::function<std::uint64_t(SceneInstanceHandle)> &a_instanceTicket)
{
    try
    {
        SceneRenderSnapshot snapshot;
        std::optional<Error> validationError;
        bool hasAllocationFailure = false;
        bool hasDirtyTransform = false;
        bool hasLightOverflow = false;
        bool hasDirectionalLightOverflow = false;
        // ゲーム用の評価済み視点と Editor の独立したプレビューで同じ描画変換を使う
        const auto setCamera = [&](const CameraView &a_view)
        {
            auto view = math::view_from_transform(a_view.pose);
            if (!view.has_value())
            {
                validationError = *view.try_error();
                return;
            }
            const auto &projection = a_view.projection;
            snapshot.camera = RenderCameraData{view.take_value(), projection.verticalFovRadians,
                                               projection.nearClip, projection.farClip};
        };
        if (a_camera == SceneCameraSource::Main)
        {
            auto selected = a_world.main_camera_view();
            if (!selected.has_value())
            {
                return Result<SceneRenderSnapshot>::failure(*selected.try_error());
            }
            if (const auto current = selected.take_value())
            {
                setCamera(*current);
            }
        }
        else
        {
            auto cameras = a_world.for_each<TransformComponent, CameraComponent>(
                [&](EntityHandle a_entity, TransformComponent &a_transform, CameraComponent &a_component) -> Result<void>
                {
                    if (snapshot.camera || (a_camera != SceneCameraSource::Preview && a_selectedCamera != a_entity))
                    {
                        return Result<void>::success();
                    }
                    if (a_transform.is_dirty())
                    {
                        hasDirtyTransform = true;
                        return Result<void>::success();
                    }
                    try
                    {
                        setCamera({a_transform.world_pose(), a_component.projection()});
                    }
                    catch (const std::bad_alloc &)
                    {
                        hasAllocationFailure = true;
                    }
                    return Result<void>::success();
                });
            if (!cameras.has_value())
            {
                return Result<SceneRenderSnapshot>::failure(*cameras.try_error());
            }
        }
        auto meshes = a_world.for_each<TransformComponent, MeshRendererComponent>(
            [&](EntityHandle a_entity, TransformComponent &a_transform, MeshRendererComponent &a_mesh) -> Result<void>
            {
                if (a_transform.is_dirty())
                {
                    hasDirtyTransform = true;
                }
                else
                {
                    try
                    {
                        auto material = a_world.find_component<MaterialComponent>(a_entity);
                        if (!material.has_value())
                        {
                            validationError = *material.try_error();
                        }
                        else
                        {
                            RenderObjectData object{a_transform.world_matrix(), std::string(a_mesh.mesh_id())};
                            object.modelMeshIndex = a_mesh.model_mesh_index();
                            object.animation = a_mesh.animation();
                            if (const auto *component = *material.try_value(); component && component->is_active())
                            {
                                if (!component->material_id().empty())
                                {
                                    object.materialId.emplace(component->material_id());
                                }
                                const auto slots = component->slot_overrides();
                                object.materialSlotOverrides.reserve(slots.size());
                                for (const auto &slot : slots)
                                {
                                    object.materialSlotOverrides.push_back({slot.slotId, slot.materialAssetId});
                                }
                            }
                            // 制作時の割当を保持し、実行中の差し替えがある Slot だけ上書きする
                            for (const auto &slot : a_mesh.live_slots())
                            {
                                auto found = std::ranges::find_if(object.materialSlotOverrides, [&](const auto &a_value)
                                { return a_value.slotId == slot.slotId; });
                                if (found != object.materialSlotOverrides.end())
                                {
                                    found->materialAssetId = slot.materialAssetId;
                                }
                                else
                                {
                                    object.materialSlotOverrides.push_back({slot.slotId, slot.materialAssetId});
                                }
                            }
                            if (const auto overrideId = a_mesh.material_override(); !overrideId.empty())
                            {
                                object.materialId.emplace(overrideId);
                            }
                            object.textureOverride = a_mesh.base_color_texture();
                            object.baseColorOverride = a_mesh.base_color();
                            object.materialParameters = a_mesh.material_parameters();
                            if (a_includeObjectIds)
                            {
                                // 別 Scene の同じ UUID を Editor の編集対象へ取り違えない
                                auto owner = a_world.scene_instance(a_entity);
                                if (!owner.has_value())
                                {
                                    validationError = *owner.try_error();
                                    return Result<void>::success();
                                }
                                const bool isStartup = !a_selectionInstance || *a_selectionInstance == *owner.try_value();
                                const auto ticket = !isStartup && a_instanceTicket
                                                        ? a_instanceTicket(*owner.try_value()) : 0;
                                if (isStartup || ticket)
                                {
                                    auto id = a_world.object_id(a_entity);
                                    if (!id.has_value())
                                    {
                                        validationError = *id.try_error();
                                        return Result<void>::success();
                                    }
                                    snapshot.objectIds.emplace_back(make_scene_object_key(ticket, *id.try_value()));
                                }
                                else
                                {
                                    snapshot.objectIds.emplace_back();
                                }
                            }
                            snapshot.objects.push_back(std::move(object));
                        }
                    }
                    catch (const std::bad_alloc &)
                    {
                        // 読取り Callback の Allocation 失敗を World の System 失敗へ持ち込まない
                        hasAllocationFailure = true;
                    }
                }
                return Result<void>::success();
            });
        if (!meshes.has_value())
        {
            return Result<SceneRenderSnapshot>::failure(*meshes.try_error());
        }
        // 投影 Object は通常の Mesh 候補に含めず、親子関係を解決した行列だけを渡す
        const auto decals = a_world.for_each<const TransformComponent, const MaterialComponent>(
            [&](EntityHandle, const TransformComponent &a_transform, const MaterialComponent &a_material)
            {
                if (!a_material.isDecal)
                {
                    return Result<void>::success();
                }
                if (a_transform.is_dirty())
                {
                    hasDirtyTransform = true;
                    return Result<void>::success();
                }
                snapshot.decals.push_back({a_transform.world_matrix(), std::string(a_material.material_id())});
                return Result<void>::success();
            });
        if (!decals.has_value())
        {
            return Result<SceneRenderSnapshot>::failure(*decals.try_error());
        }
        const auto lines = a_world.for_each<const TransformComponent, const LineRendererComponent>(
            [&](EntityHandle, const TransformComponent &a_transform, const LineRendererComponent &a_line)
            {
                if (a_transform.is_dirty())
                {
                    hasDirtyTransform = true;
                    return Result<void>::success();
                }
                auto start = math::transform_point(a_line.local.start, a_transform.world_matrix());
                auto end = math::transform_point(a_line.local.end, a_transform.world_matrix());
                if (!start.has_value() || !end.has_value() || !is_valid_render_line(a_line.local) ||
                    snapshot.lines.size() == k_maxRenderLines)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "RenderScene.line"});
                }
                snapshot.lines.push_back({start.take_value(), end.take_value(), a_line.local.color});
                return Result<void>::success();
            });
        if (!lines.has_value())
        {
            return Result<SceneRenderSnapshot>::failure(*lines.try_error());
        }
        auto lights = a_world.for_each<const TransformComponent, const PointLightComponent>(
            [&](EntityHandle, const TransformComponent &a_transform, const PointLightComponent &a_light) -> Result<void>
            {
                if (a_transform.is_dirty())
                {
                    hasDirtyTransform = true;
                }
                else if (snapshot.pointLights.size() >= k_maxRenderPointLights)
                {
                    hasLightOverflow = true;
                }
                else
                {
                    try
                    {
                        // 位置は親子同期済みの World 値を使い、範囲は Scale から独立させる
                        const RenderPointLight light{a_transform.world_pose().position, a_light.range, a_light.color,
                                                     a_light.intensity, a_light.castsShadow ? 1u : 0u};
                        if (!is_valid_render_point_light(light))
                        {
                            validationError = Error{ErrorCategory::InvalidArgument, "RenderScene.point_light"};
                            return Result<void>::success();
                        }
                        snapshot.pointLights.push_back(light);
                    }
                    catch (const std::bad_alloc &)
                    {
                        hasAllocationFailure = true;
                    }
                }
                return Result<void>::success();
            });
        if (!lights.has_value())
        {
            return Result<SceneRenderSnapshot>::failure(*lights.try_error());
        }
        auto directionalLights = a_world.for_each<const TransformComponent, const DirectionalLightComponent>(
            [&](EntityHandle, const TransformComponent &a_transform, const DirectionalLightComponent &a_light)
                -> Result<void>
            {
                if (a_transform.is_dirty())
                {
                    hasDirtyTransform = true;
                    return Result<void>::success();
                }
                if (snapshot.directionalLights.size() >= k_maxRenderDirectionalLights)
                {
                    hasDirectionalLightOverflow = true;
                    return Result<void>::success();
                }
                try
                {
                    // 親子同期済みの回転だけを使い、平行移動と Scale から照射方向を独立させる
                    auto direction = math::rotate(a_transform.world_pose().rotation, math::float3{0.0f, 0.0f, -1.0f});
                    if (!direction.has_value())
                    {
                        validationError = *direction.try_error();
                        return Result<void>::success();
                    }
                    const RenderDirectionalLight light{direction.take_value(), a_light.intensity, a_light.color,
                                                       a_light.castsShadow ? 1u : 0u};
                    if (!is_valid_render_directional_light(light))
                    {
                        validationError = Error{ErrorCategory::InvalidArgument, "RenderScene.directional_light"};
                        return Result<void>::success();
                    }
                    snapshot.directionalLights.push_back(light);
                }
                catch (const std::bad_alloc &)
                {
                    hasAllocationFailure = true;
                }
                return Result<void>::success();
            });
        if (!directionalLights.has_value())
        {
            return Result<SceneRenderSnapshot>::failure(*directionalLights.try_error());
        }
        auto spotLights = a_world.for_each<const TransformComponent, const SpotLightComponent>(
            [&](EntityHandle, const TransformComponent &a_transform, const SpotLightComponent &a_light) -> Result<void>
            {
                if (a_transform.is_dirty())
                {
                    hasDirtyTransform = true;
                    return Result<void>::success();
                }
                if (snapshot.pointLights.size() + snapshot.spotLights.size() >= k_maxRenderPointLights)
                {
                    hasLightOverflow = true;
                    return Result<void>::success();
                }
                try
                {
                    // 親子同期済みの位置・回転を使い、照射距離と円錐の角度を Scale から独立させる
                    const auto &pose = a_transform.world_pose();
                    auto direction = math::rotate(pose.rotation, math::float3{0.0f, 0.0f, -1.0f});
                    if (!direction.has_value())
                    {
                        validationError = *direction.try_error();
                        return Result<void>::success();
                    }
                    const auto angles = spot_light_angle_cosines(a_light.innerAngleDegrees, a_light.outerAngleDegrees);
                    if (!angles)
                    {
                        validationError = Error{ErrorCategory::InvalidArgument, "RenderScene.spot_light_angles"};
                        return Result<void>::success();
                    }
                    const RenderSpotLight light{pose.position, a_light.range, a_light.color, a_light.intensity,
                                                direction.take_value(), angles->outer, angles->inner,
                                                a_light.castsShadow ? 1u : 0u};
                    if (!is_valid_render_spot_light(light))
                    {
                        validationError = Error{ErrorCategory::InvalidArgument, "RenderScene.spot_light"};
                        return Result<void>::success();
                    }
                    snapshot.spotLights.push_back(light);
                }
                catch (const std::bad_alloc &)
                {
                    hasAllocationFailure = true;
                }
                return Result<void>::success();
            });
        if (!spotLights.has_value())
        {
            return Result<SceneRenderSnapshot>::failure(*spotLights.try_error());
        }
        // 常設の光源を優先し、演出の光源は残った予算内で追加する
        if (a_resolveEffect)
        {
            auto remainingParticles = k_maxViewEffectParticles;
            auto effects = a_world.for_each<const TransformComponent, const EffectComponent>(
                [&](EntityHandle a_entity, const TransformComponent &a_transform, const EffectComponent &a_effect) -> Result<void>
                {
                    if (!a_effect.playOnStart || a_effect.effectAssetId.empty())
                    {
                        return Result<void>::success();
                    }
                    if (a_transform.is_dirty())
                    {
                        hasDirtyTransform = true;
                        return Result<void>::success();
                    }
                    auto resolved = a_resolveEffect(a_effect.effectAssetId);
                    if (!resolved.has_value())
                    {
                        validationError = *resolved.try_error();
                        return Result<void>::success();
                    }
                    auto key = effect_instance_key(a_entity.world, a_entity.index);
                    key = effect_instance_key(key, a_entity.generation);
                    key = effect_instance_key(key, a_effect.playbackRevision);
                    for (const unsigned char ch : a_effect.effectAssetId)
                    {
                        key = effect_instance_key(key, ch);
                    }
                    const EffectSampleInput input{a_transform.world_pose(), a_effect.ageSeconds, a_effect.seed,
                                                  a_effect.parameters, {}, 0, key};
                    auto appended = append_effect_snapshot(snapshot, remainingParticles, *resolved.try_value(),
                                                           input, a_resolveEffect);
                    if (!appended.has_value())
                    {
                        validationError = *appended.try_error();
                    }
                    return Result<void>::success();
                });
            if (!effects.has_value())
            {
                return Result<SceneRenderSnapshot>::failure(*effects.try_error());
            }
        }
        if (hasAllocationFailure)
        {
            return Result<SceneRenderSnapshot>::failure({ErrorCategory::PlatformFailure, "RenderScene.allocation"});
        }
        if (hasLightOverflow)
        {
            return Result<SceneRenderSnapshot>::failure({ErrorCategory::InvalidState, "RenderScene.local_light_capacity"});
        }
        if (hasDirectionalLightOverflow)
        {
            return Result<SceneRenderSnapshot>::failure(
                {ErrorCategory::InvalidState, "RenderScene.directional_light_capacity"});
        }
        if (hasDirtyTransform)
            return Result<SceneRenderSnapshot>::failure(
                {ErrorCategory::InvalidState, "RenderScene.transform_not_synchronized"});
        if (validationError)
        {
            return Result<SceneRenderSnapshot>::failure(std::move(*validationError));
        }
        auto widgets = extract_game_ui(a_world);
        if (!widgets.has_value())
        {
            return Result<SceneRenderSnapshot>::failure(*widgets.try_error());
        }
        snapshot.gameUi = widgets.take_value();
        return Result<SceneRenderSnapshot>::success(std::move(snapshot));
    }
    catch (const std::bad_alloc &)
    {
        return Result<SceneRenderSnapshot>::failure({ErrorCategory::PlatformFailure, "RenderScene.allocation"});
    }
}
} // namespace cue

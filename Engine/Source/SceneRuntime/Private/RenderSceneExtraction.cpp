#include <SceneRuntime/RenderSceneExtraction.h>

#include <new>
#include <utility>

#include <Math/Projection.h>
#include <Math/Quaternion.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/DirectionalLightComponent.h>
#include <Runtime/Components/MaterialComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/PointLightComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

namespace cue
{
Result<SceneRenderSnapshot> extract_render_scene(World &a_world, bool a_includeObjectIds, SceneCameraSource a_camera,
                                                std::optional<SceneInstanceHandle> a_selectionInstance,
                                                std::optional<EntityHandle> a_selectedCamera)
{
    try
    {
        SceneRenderSnapshot snapshot;
        std::optional<Error> validationError;
        bool hasAllocationFailure = false;
        bool hasDirtyTransform = false;
        bool hasLightOverflow = false;
        bool hasDirectionalLightOverflow = false;
        if (a_camera == SceneCameraSource::Main)
        {
            auto selected = a_world.main_camera();
            if (!selected.has_value())
            {
                return Result<SceneRenderSnapshot>::failure(*selected.try_error());
            }
            a_selectedCamera = selected.take_value();
        }
        auto cameras = a_world.for_each<TransformComponent, CameraComponent>(
            [&](EntityHandle a_entity, TransformComponent &a_transform, CameraComponent &a_component) -> Result<void>
            {
                // Editor の候補選択と Runtime の Main Camera を同じ描画値へ変換する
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
                    auto view = math::view_from_transform(a_transform.world_pose());
                    if (!view.has_value())
                        validationError = *view.try_error();
                    else
                    {
                        const auto &projection = a_component.projection();
                        snapshot.camera = RenderCameraData{view.take_value(), projection.verticalFovRadians,
                                                           projection.nearClip, projection.farClip};
                    }
                }
                catch (const std::bad_alloc &)
                {
                    hasAllocationFailure = true;
                }
                // 描画入力の不正で World の System 失敗状態へ遷移させない
                return Result<void>::success();
            });
        if (!cameras.has_value())
            return Result<SceneRenderSnapshot>::failure(*cameras.try_error());
        auto meshes = a_world.for_each<TransformComponent, MeshRendererComponent>(
            [&](EntityHandle a_entity, TransformComponent &a_transform, MeshRendererComponent &a_mesh) -> Result<void>
            {
                if (a_transform.is_dirty())
                    hasDirtyTransform = true;
                else
                {
                    try
                    {
                        auto material = a_world.find_component<MaterialComponent>(a_entity);
                        if (!material.has_value())
                            validationError = *material.try_error();
                        else
                        {
                            RenderObjectData object{a_transform.world_matrix(), std::string(a_mesh.mesh_id())};
                            object.modelMeshIndex = a_mesh.model_mesh_index();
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
                            if (const auto overrideId = a_mesh.material_override(); !overrideId.empty())
                            {
                                object.materialId.emplace(overrideId);
                            }
                            object.textureOverride = a_mesh.base_color_texture();
                            object.baseColorOverride = a_mesh.base_color();
                            if (a_includeObjectIds)
                            {
                                // 別 Scene の同じ UUID を Editor の編集対象へ取り違えない
                                auto owner = a_world.scene_instance(a_entity);
                                if (!owner.has_value())
                                {
                                    validationError = *owner.try_error();
                                    return Result<void>::success();
                                }
                                if (!a_selectionInstance || *a_selectionInstance == *owner.try_value())
                                {
                                    auto id = a_world.object_id(a_entity);
                                    if (!id.has_value())
                                    {
                                        validationError = *id.try_error();
                                        return Result<void>::success();
                                    }
                                    snapshot.objectIds.emplace_back(*id.try_value());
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
            return Result<SceneRenderSnapshot>::failure(*meshes.try_error());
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
                        snapshot.pointLights.push_back({a_transform.world_pose().position, a_light.range,
                                                        a_light.color, a_light.intensity});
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
                    const RenderDirectionalLight light{direction.take_value(), a_light.intensity, a_light.color};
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
        if (hasAllocationFailure)
            return Result<SceneRenderSnapshot>::failure({ErrorCategory::PlatformFailure, "RenderScene.allocation"});
        if (hasLightOverflow)
        {
            return Result<SceneRenderSnapshot>::failure({ErrorCategory::InvalidState, "RenderScene.point_light_capacity"});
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
            return Result<SceneRenderSnapshot>::failure(std::move(*validationError));
        return Result<SceneRenderSnapshot>::success(std::move(snapshot));
    }
    catch (const std::bad_alloc &)
    {
        return Result<SceneRenderSnapshot>::failure({ErrorCategory::PlatformFailure, "RenderScene.allocation"});
    }
}
} // namespace cue

#include <SceneRuntime/RenderSceneExtraction.h>

#include <new>
#include <utility>

#include <Math/Projection.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/MaterialComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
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
                            if (const auto overrideId = a_mesh.material_override(); !overrideId.empty())
                            {
                                object.materialId.emplace(overrideId);
                            }
                            else if (const auto *component = *material.try_value();
                                     component && component->is_active() && !component->material_id().empty())
                            {
                                object.materialId.emplace(component->material_id());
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
        if (hasAllocationFailure)
            return Result<SceneRenderSnapshot>::failure({ErrorCategory::PlatformFailure, "RenderScene.allocation"});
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

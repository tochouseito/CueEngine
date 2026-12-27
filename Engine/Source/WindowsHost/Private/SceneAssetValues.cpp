#include "SceneAssetValues.h"

#include <new>
#include <utility>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Assets/ResourceManager.h>

namespace cue
{
SceneMaterialDesc make_scene_material_desc(const MaterialResource &a_resource)
{
    const auto &material = a_resource.material;
    return {material.assetId, material.baseColor, a_resource.texture, material.metallicRoughness,
            a_resource.metallicRoughnessTexture, effective_material_alpha(material), a_resource.normalTexture,
            a_resource.emissiveTexture, a_resource.occlusionTexture, material.surface.layers,
            a_resource.anisotropyTexture, a_resource.coatNormalTexture, a_resource.program};
}
} // namespace cue

namespace cue::detail
{
Result<std::shared_ptr<const TextureResource>> make_texture_resource(Result<TextureData> a_decoded,
                                                                      const std::string &a_id)
{
    using textureResult = Result<std::shared_ptr<const TextureResource>>;
    if (!a_decoded.has_value())
        return textureResult::failure(std::move(*a_decoded.try_error()));
    return textureResult::success(std::make_shared<const TextureResource>(TextureResource{a_decoded.take_value(), a_id}));
}

Result<SceneAssets> load_scene_assets(ResourceManager &a_manager, std::span<const ModelAsset> a_models,
                                    std::span<const MaterialAsset> a_materials, std::stop_token a_stop)
{
    using sceneResult = Result<SceneAssets>;
    try
    {
        SceneAssets assets;
        // Material の登録値を作り終わるまで Model が解決した依存を再利用する
        assets.meshes.reserve(a_models.size());
        std::vector<std::shared_ptr<const ModelResource>> models;
        models.reserve(a_models.size());
        for (const auto &asset : a_models)
        {
            auto id = AssetId::parse(asset.assetId, AssetKind::Model);
            if (!id.has_value())
                return sceneResult::failure(std::move(*id.try_error()));
            auto loaded = a_manager.load_model(*id.try_value(), a_stop);
            if (!loaded.has_value())
                return sceneResult::failure(std::move(*loaded.try_error()));
            auto resource = loaded.take_value();
            if (resource->asset.materialAssetId != asset.materialAssetId || resource->asset.meshes != asset.meshes ||
                resource->asset.materialSlots != asset.materialSlots)
            {
                return sceneResult::failure({ErrorCategory::InvalidState, "SceneAssets.model_changed:" + asset.assetId});
            }
            // 同じ Geometry を保持する MeshPool が、過去 Material や Texture まで延命しないようにする
            assets.meshes.push_back(make_scene_mesh_desc(resource->asset, resource->mesh));
            models.push_back(std::move(resource));
        }

        // Material は Model からの参照があればその結果を再利用し、Texture も同じ所有値を共有する
        assets.materials.reserve(a_materials.size());
        for (const auto &asset : a_materials)
        {
            auto id = AssetId::parse(asset.assetId, AssetKind::Material);
            if (!id.has_value())
                return sceneResult::failure(std::move(*id.try_error()));
            auto loaded = a_manager.load_material(*id.try_value(), a_stop);
            if (!loaded.has_value())
                return sceneResult::failure(std::move(*loaded.try_error()));
            assets.materials.push_back(make_scene_material_desc(**loaded.try_value()));
        }
        if (a_stop.stop_requested())
            return sceneResult::failure({ErrorCategory::InvalidState, "ResourceManager.cancelled"});
        return sceneResult::success(std::move(assets));
    }
    catch (const std::bad_alloc &)
    {
        return sceneResult::failure({ErrorCategory::PlatformFailure, "SceneAssets.allocation"});
    }
}
} // namespace cue::detail

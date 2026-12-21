#include <WindowsHost/SceneAssets.h>

#include <bit>
#include <new>
#include <set>
#include <string_view>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Assets/AssetPack.h>
#include <Assets/ResourceManager.h>
#include <Platform/FileSystem.h>
#include <Scene/Scene.h>

#include "SceneAssetValues.h"

namespace cue
{
Result<std::unique_ptr<AssetPack>> open_product_asset_pack(IFileSystem &a_files, const Path &a_appDirectory,
                                                          bool a_requiresPack, const MemoryAllocator &a_allocator,
                                                          std::stop_token a_stop)
{
    using packResult = Result<std::unique_ptr<AssetPack>>;
    if (a_stop.stop_requested())
    {
        return packResult::failure({ErrorCategory::InvalidState, "AssetPack.cancelled"});
    }
    auto file = a_appDirectory.join(k_gameAssetPack);
    if (!file.has_value())
    {
        return packResult::failure(*file.try_error());
    }
    auto info = a_files.stat(*file.try_value());
    if (!info.has_value())
    {
        return packResult::failure(*info.try_error());
    }
    if (!*info.try_value())
        return a_requiresPack ? packResult::failure({ErrorCategory::InvalidArgument, "GameApp.asset_pack_missing"})
                              : packResult::success(nullptr);
    auto pack = AssetPack::open_index_async(a_files, *file.try_value(), a_allocator, a_stop);
    if (!pack.has_value())
    {
        return packResult::failure(*pack.try_error());
    }
    try
    {
        return packResult::success(std::make_unique<AssetPack>(pack.take_value()));
    }
    catch (const std::bad_alloc &)
    {
        return packResult::failure({ErrorCategory::PlatformFailure, "AssetPack.allocation"});
    }
}

Result<std::unique_ptr<ResourceManager>> create_product_resource_manager(const AssetPack *a_pack, JobSystem *&a_cpuJobs)
{
    if (!a_pack)
    {
        return ResourceManager::create_builtin();
    }
    try
    {
        // Pack の索引だけを開いた段階では、要求を受けた ID の本文だけを検証する
        return ResourceManager::create_for_startup({
            [a_pack, &a_cpuJobs](const AssetId &a_id, std::stop_token a_stop)
            { return detail::make_texture_resource(a_pack->read_texture(a_id.text(), a_stop, a_cpuJobs), a_id.text()); },
            [a_pack](const AssetId &a_id, std::stop_token a_stop)
            { return a_pack->read_material(a_id.text(), a_stop); },
            [a_pack, &a_cpuJobs](const AssetId &a_id, std::stop_token a_stop)
            { return a_pack->read_model(a_id.text(), a_stop, a_cpuJobs); },
            [a_pack](const AssetId &a_id, std::stop_token a_stop)
            { return a_pack->read_scene_buffer(a_id, a_stop); },
            [a_pack](const AssetId &a_id, std::stop_token a_stop)
            { return a_pack->read_prefab(a_id, a_stop); },
            [a_pack](std::stop_token a_stop)
            { return a_pack->read_tables(a_stop); },
            [a_pack](const AssetId &a_id, std::stop_token a_stop)
            { return a_pack->read_audio(a_id, a_stop); },
            [a_pack](const AssetId &a_id, std::stop_token a_stop)
            { return a_pack->read_effect(a_id, a_stop); },
        });
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::unique_ptr<ResourceManager>>::failure(
            {ErrorCategory::PlatformFailure, "SceneAssets.allocation"});
    }
}

Result<ProductSceneAssets> load_product_assets(const Scene &a_scene, ResourceManager &a_manager, std::stop_token a_stop)
{
    using assetResult = Result<ProductSceneAssets>;
    if (a_stop.stop_requested())
    {
        return assetResult::failure({ErrorCategory::InvalidState, "ResourceManager.cancelled"});
    }
    try
    {
        auto tables = a_manager.preload_tables(a_stop);
        if (!tables.has_value())
        {
            return assetResult::failure(std::move(*tables.try_error()));
        }
        std::set<std::string_view> modelIds;
        std::set<std::string_view> materialIds;
        std::set<std::string_view> effectIds;
        std::set<std::string_view> uiTextureIds;
        // 非 Active Object も後で有効化できるよう、Scene が持つ直接参照はすべて対象にする
        for (const auto &object : a_scene.descriptor().objects)
        {
            if (object.mesh)
            {
                modelIds.insert(object.mesh->assetId);
            }
            if (object.material)
            {
                materialIds.insert(object.material->assetId);
            }
            if (object.effect && !object.effect->effectAssetId.empty())
            {
                effectIds.insert(object.effect->effectAssetId);
            }
            if (object.gameUi && !object.gameUi->textureAssetId.empty())
            {
                uiTextureIds.insert(object.gameUi->textureAssetId);
            }
            for (const auto &override : object.materialSlotOverrides)
            {
                materialIds.insert(override.materialAssetId);
            }
        }

        ProductSceneAssets selected;
        if (const auto &skybox = a_scene.descriptor().skybox)
        {
            if (skybox->isDiffuseIblEnabled && !skybox->cookedDiffuseIbl)
            {
                return assetResult::failure({ErrorCategory::InvalidArgument, "Scene.diffuse_ibl_not_cooked"});
            }
            if (skybox->isSpecularIblEnabled && !skybox->hasCookedSpecularIbl)
            {
                return assetResult::failure({ErrorCategory::InvalidArgument, "Scene.specular_ibl_not_cooked"});
            }
            auto id = AssetId::parse(skybox->textureAssetId, AssetKind::Texture);
            if (!id.has_value())
            {
                return assetResult::failure(*id.try_error());
            }
            auto loaded = a_manager.load_texture(*id.try_value(), a_stop);
            if (!loaded.has_value())
            {
                return assetResult::failure(*loaded.try_error());
            }
            if (!(*loaded.try_value())->data.isCube)
            {
                return assetResult::failure({ErrorCategory::InvalidArgument, "Scene.skybox_not_cubemap"});
            }
            if (skybox->isDiffuseIblEnabled && (*loaded.try_value())->data.format != TextureFormat::Rgba16Float)
            {
                return assetResult::failure({ErrorCategory::InvalidArgument, "DiffuseIbl.requires_hdr_cubemap"});
            }
            const auto &cube = (*loaded.try_value())->data;
            if (skybox->hasCookedSpecularIbl && (cube.format != TextureFormat::Rgba16Float || cube.width < 2u ||
                cube.mipCount != std::bit_width(cube.width)))
            {
                return assetResult::failure({ErrorCategory::InvalidArgument, "Scene.specular_ibl_cubemap"});
            }
            selected.skybox = loaded.take_value();
        }
        selected.models.reserve(modelIds.size());
        selected.render.meshes.reserve(modelIds.size());
        for (const auto &text : modelIds)
        {
            auto id = AssetId::parse(text, AssetKind::Model);
            if (!id.has_value())
            {
                return assetResult::failure(*id.try_error());
            }
            auto loaded = a_manager.load_model(*id.try_value(), a_stop);
            if (!loaded.has_value())
            {
                return assetResult::failure(*loaded.try_error());
            }
            auto model = loaded.take_value();
            // Model の既定 Material を描画へ公開し、Scene の直接参照と同じ ID は一度にまとめる
            if (model->material)
            {
                materialIds.insert(model->material->material.assetId);
            }
            for (const auto &material : model->materials)
            {
                if (material)
                {
                    materialIds.insert(material->material.assetId);
                }
            }
            if (text == k_cubeMeshId)
            {
                selected.builtinCube = model->mesh;
            }
            else
            {
                selected.render.meshes.push_back(make_scene_mesh_desc(model->asset, model->mesh));
            }
            selected.models.push_back(std::move(model));
        }

        selected.materials.reserve(materialIds.size());
        selected.render.materials.reserve(materialIds.size());
        for (const auto &text : materialIds)
        {
            auto id = AssetId::parse(text, AssetKind::Material);
            if (!id.has_value())
            {
                return assetResult::failure(*id.try_error());
            }
            auto loaded = a_manager.load_material(*id.try_value(), a_stop);
            if (!loaded.has_value())
            {
                return assetResult::failure(*loaded.try_error());
            }
            auto material = loaded.take_value();
            selected.render.materials.push_back(make_scene_material_desc(*material));
            selected.materials.push_back(std::move(material));
        }
        std::set<std::string, std::less<>> spriteTextures;
        for (const auto id : effectIds)
        {
            auto effect = a_manager.read_effect(id, a_stop);
            if (!effect.has_value())
            {
                return assetResult::failure(*effect.try_error());
            }
            // GameSession にも同じ定義を渡し、起動直後の Snapshot で再読込しない
            auto resource = std::make_shared<const EffectResource>(effect.take_value());
            selected.effects.push_back(resource);
            for (const auto &texture : resource->textures)
            {
                if (spriteTextures.insert(texture->assetId).second)
                {
                    selected.render.materials.push_back({texture->assetId, {1, 1, 1, 1}, texture});
                }
            }
        }
        for (const auto assetId : uiTextureIds)
        {
            if (!spriteTextures.emplace(assetId).second)
            {
                continue;
            }
            auto id = AssetId::parse(assetId, AssetKind::Texture);
            if (!id.has_value())
            {
                return assetResult::failure(*id.try_error());
            }
            auto texture = a_manager.load_texture(*id.try_value(), a_stop);
            if (!texture.has_value())
            {
                return assetResult::failure(*texture.try_error());
            }
            if ((*texture.try_value())->data.isCube)
            {
                return assetResult::failure({ErrorCategory::InvalidArgument, "Scene.game_ui_texture_not_2d"});
            }
            selected.render.materials.push_back({std::string(assetId), {1, 1, 1, 1}, texture.take_value()});
        }
        if (a_stop.stop_requested())
        {
            return assetResult::failure({ErrorCategory::InvalidState, "ResourceManager.cancelled"});
        }
        return assetResult::success(std::move(selected));
    }
    catch (const std::bad_alloc &)
    {
        return assetResult::failure({ErrorCategory::PlatformFailure, "SceneAssets.allocation"});
    }
}
} // namespace cue

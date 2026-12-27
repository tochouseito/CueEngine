#pragma once

#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <SceneRender/SceneRenderer.h>

namespace cue
{
class AssetCatalog;
class AssetPack;
class IFileSystem;
class JobSystem;
class MemoryAllocator;
class ResourceManager;
class Scene;
class ThreadFactory;
struct EffectResource;
struct MaterialAsset;
struct MaterialResource;
struct ModelResource;
struct ProjectTextureCache;

/// @brief Editor・製品起動・追加読込で表面係数と全 Map を同じ描画定義へ変換する
[[nodiscard]] SceneMaterialDesc make_scene_material_desc(const MaterialResource &a_resource);

/// @brief 描画登録前の Mesh・Material・Texture を同じ Asset 世代として所有する
struct SceneAssets final
{
    std::vector<SceneMeshDesc> meshes;
    std::vector<SceneMaterialDesc> materials;
};

/// @brief Scene・Preview の粒子と UI が使う直接参照。読込中は呼出側が Snapshot を保持する
struct SceneEffectReferences final
{
    std::vector<std::string_view> textures;
    std::vector<std::string_view> models;
    std::vector<std::string_view> materials;
};

/// @brief 描画に必要な直接参照を集める。Editor は文字列を所有し、同期読み込みは Snapshot から借用する
template <class Id, class Compare>
void collect_scene_render_ids(std::span<const RenderObjectData> a_objects, std::span<const RenderDecalData> a_decals,
                              const SceneEffectReferences &a_effects, std::set<Id, Compare> &a_models,
                              std::set<Id, Compare> &a_materials)
{
    for (const auto id : a_effects.models)
    {
        a_models.emplace(id);
    }
    for (const auto id : a_effects.materials)
    {
        a_materials.emplace(id);
    }
    for (const auto &decal : a_decals)
    {
        a_materials.insert(decal.materialId);
    }
    for (const auto &object : a_objects)
    {
        a_models.insert(object.meshId);
        if (object.materialId)
        {
            a_materials.insert(*object.materialId);
        }
        for (const auto &slot : object.materialSlotOverrides)
        {
            a_materials.insert(slot.materialAssetId);
        }
    }
}

/// @brief 製品 Scene の描画入力と、Runtime でも同じ読み込み結果を使うための CPU 所有参照
struct ProductSceneAssets final
{
    SceneAssets render;
    std::shared_ptr<const MeshData> builtinCube;
    std::vector<std::shared_ptr<const ModelResource>> models;
    std::vector<std::shared_ptr<const MaterialResource>> materials;
    std::shared_ptr<const TextureResource> skybox;
    std::vector<std::shared_ptr<const EffectResource>> effects;
};

/// @brief Play から受信した ID を Catalog で解決し、上書き用の二次元画像を所有参照で返す
/// Editor の Owner Thread で直列に呼ぶ。入力は呼出中だけ借用し、失敗時に部分画像を公開しない
[[nodiscard]] Result<std::shared_ptr<const TextureResource>> load_project_texture_override(
    IFileSystem &a_files, const AssetCatalog &a_catalog, std::string_view a_textureAssetId);

/// @brief Catalog の Cubemap を背景用に読み、検証済みの CPU 資源を返す
/// FileSystem と Catalog は呼出中だけ借用し、返却値は選択中の Scene と描画 Frame が共有できる
[[nodiscard]] Result<std::shared_ptr<const TextureResource>> load_project_skybox(
    IFileSystem &a_files, const AssetCatalog &a_catalog, std::string_view a_textureAssetId);

/// @brief 制作時の Catalog を検証して、Owner Thread で描画用の所有値を用意する
/// @param a_textureCache 同じ Project の再読込で再利用する Snapshot。読込が成功した時だけ置き換える
/// @param a_stop 同期 I/O の完了後に準備を取り消せる。取消時は従来の Snapshot を維持する
[[nodiscard]] Result<SceneAssets> load_project_assets(IFileSystem &a_files, const Path &a_contentRoot,
                                                     std::shared_ptr<const ProjectTextureCache> *a_textureCache = nullptr,
                                                     std::stop_token a_stop = {});
/// @brief 検証済み Catalog の Model と Material を描画用に読み込む
/// @param a_textureCache 同じ Project の再読込で再利用する Snapshot。読込が成功した時だけ置き換える
/// @param a_stop 同期 I/O の完了後に準備を取り消せる。取消時は従来の Snapshot を維持する
/// @param a_objects 指定時は Object とその Model に紐付く描画 Asset だけを読み込む。呼出中だけ借用する
/// @param a_effects 表示中の Effect や UI の参照 ID。Scene と同じ登録世代へ追加する
[[nodiscard]] Result<SceneAssets> load_project_assets(IFileSystem &a_files, const AssetCatalog &a_catalog,
                                                     std::shared_ptr<const ProjectTextureCache> *a_textureCache = nullptr,
                                                     std::stop_token a_stop = {},
                                                     std::optional<std::span<const RenderObjectData>> a_objects = {},
                                                     const SceneEffectReferences &a_effects = {},
                                                     std::span<const RenderDecalData> a_decals = {},
                                                     const MaterialAsset *a_preview = nullptr);

/// @brief 製品用 Pack の所有権を返す。未配置の場合は共通 Loader の構築前に失敗する
/// 開く処理の間は呼出 Thread が待機する。FileSystem と Allocator は Pack より長く維持する
[[nodiscard]] Result<std::unique_ptr<AssetPack>> open_product_asset_pack(
    IFileSystem &a_files, const Path &a_appDirectory, const MemoryAllocator &a_allocator,
    std::stop_token a_stop = {});

/// @brief 同じ Pack を起動と実行時の型別 Loader で共有する。組み込みも同じ Manager から解決する
/// Pack と JobSystem の Pointer を置く変数は Manager の破棄まで維持する
/// 起動 Worker での使用を終えてから、Owner Thread がその変数を設定して start_async を呼ぶ
[[nodiscard]] Result<std::unique_ptr<ResourceManager>> create_product_resource_manager(
    const AssetPack &a_source, JobSystem *&a_cpuJobs);

/// @brief Play Process から、Project の Scene・Prefab と描画 Asset を非同期で読む
/// FileSystem は Manager の停止完了まで、ThreadFactory は作成中だけ借用する
[[nodiscard]] Result<std::unique_ptr<ResourceManager>> create_project_streaming_manager(
    IFileSystem &a_files, const Path &a_contentRoot, ThreadFactory &a_factory);

/// @brief Scene の直接参照と Model の既定 Material を解決し、描画入力と依存資産の所有参照を返す
/// 起動 Worker が呼ぶ。Scene と Manager は呼出中だけ借用する。失敗時は描画側へ公開しない
[[nodiscard]] Result<ProductSceneAssets> load_product_assets(const Scene &a_scene, ResourceManager &a_manager,
                                                              std::stop_token a_stop = {});
} // namespace cue

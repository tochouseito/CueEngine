#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <Animation/SkeletalAnimation.h>
#include <Assets/MeshOptimization.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12MeshPool.h>
#include <RHI/MeshPool.h>
#include <SceneRender/SceneRenderer.h>

#include "DX12MeshUpload.h"
#include "DX12SceneHiZ.h"

namespace cue::dx12::scene_mesh
{
inline constexpr std::uint32_t k_depthBins = 8;
inline constexpr std::uint32_t k_computeGroupSize = 64;
// 候補がすべて別 Group の場合も Reset の 1 次元 Dispatch で扱える件数
inline constexpr auto k_dispatchGroupLimit = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
inline constexpr std::uint32_t k_maxDraws = k_dispatchGroupLimit * k_computeGroupSize / k_depthBins;

using MeshSphere = MeshBoundingSphere;

/// @brief MeshPool の頂点と同じ Fence で公開し、GPU 枠が描画完了まで保持する
struct SceneMeshlets final
{
    std::shared_ptr<dx12::DX12GpuResource> data;
    std::array<std::uint64_t, 2> geometryOffsets{};
    std::uint64_t boundsOffset = 0;
    std::uint64_t conesOffset = 0;
    std::vector<MeshletRange> sections;
};

/// @brief 各 Joint が動かす基準頂点を保守的に包み、姿勢ごとの合成範囲を求める
struct SkinBounds final
{
    math::double3 lower{};
    math::double3 upper{};
    bool hasPoint = false;

    /// @brief Joint に属する頂点を一つ加える
    void include(math::double3 a_point) noexcept;
    /// @brief 非一様 Scale と負 Scale を含めて Joint の変形後の全頂点を包む
    void extend(const SkinBounds &a_bounds, const math::float4x4 &a_deform) noexcept;
    /// @brief 非負 Weight の正規化加重和は合成 AABB 内にある。GPU 演算の丸め分も確保する
    [[nodiscard]] MeshSphere sphere() const noexcept;
};

/// @brief Model 世代が保持する元頂点の重みと Render Thread 専用の姿勢計算
struct SceneSkin final
{
    std::unique_ptr<SkeletalAnimation> animation;
    std::unique_ptr<dx12::DX12GpuResource> influences;
    std::vector<SkinBounds> jointBounds;
    SkinBounds unweighted;
};

/// @brief 作業 Thread が準備した VB／IB と Bounds、LOD の選択情報を公開側へ渡す
struct PreparedSceneMesh final
{
    dx12::DX12PreparedMeshUpload upload;
    MeshSphere bounds;
    double billboardRadius;
    std::vector<meshSectionLods> lods;
    std::shared_ptr<const MeshletBounds> meshletBounds;
    std::shared_ptr<const SceneMeshlets> meshlets;
    SceneSkin skin;
};

/// @brief Project Mesh の Pool Handle を複数の公開世代で共有する
/// Backend が Pool を所有し、記録済み GPU Frame の Lease は退役後も転送・描画完了まで有効
struct RegisteredMesh final
{
    /// @brief 同じ Geometry を再登録した場合の比較に CPU 正本を保持する
    RegisteredMesh(IMeshPool &a_pool, std::shared_ptr<const MeshData> a_source,
                   std::span<const SceneMeshSection> a_sections, std::span<const ModelLodLevel> a_levels = {});

    /// @brief 最後の公開世代が参照を返した時点で、新規 Lease の取得を止める
    ~RegisteredMesh();

    /// @brief Render Thread が初めて Hi-Z に使う時だけ不変 Geometry の遮蔽候補を抽出する
    [[nodiscard]] std::span<const dx12::SceneOccluderTriangle> occluder_triangles() const;

    /// @brief 提出済み Mesh に準備結果を反映する。LOD の更新では既存の Meshlet を引き継ぐ
    void apply_prepared(PreparedSceneMesh &&a_prepared, bool a_isLodOnly);

    IMeshPool &pool;
    std::shared_ptr<const MeshData> source;
    std::shared_ptr<const MeshletBounds> meshletBounds;
    std::shared_ptr<const SceneMeshlets> meshlets;
    SceneSkin skin;
    std::vector<MeshIndexRange> ranges;
    std::vector<ModelLodLevel> lodLevels;
    std::vector<meshSectionLods> lods;
    bool lodPrepared = false;
    MeshSphere bounds;
    double billboardRadius = 0.0;
    MeshHandle handle;
    mutable std::optional<std::vector<dx12::SceneOccluderTriangle>> occluders;
};

/// @brief 描画範囲は公開世代ごとに所有し、同じ Geometry なら Pool Handle を共有する
struct SceneMeshEntry final
{
    std::shared_ptr<const RegisteredMesh> geometry;
    std::vector<SceneMeshSection> sections;
    std::vector<MeshSphere> sectionBounds;
    std::vector<SceneModelMeshRange> modelMeshes;
    std::vector<MeshSphere> modelMeshBounds;
};

using sceneMeshSet = std::map<std::string, SceneMeshEntry, std::less<>>;

/// @brief 準備中の Mesh 世代と、Copy Queue に提出する新規 Geometry を所有する
struct SceneMeshUpdate final
{
    std::shared_ptr<sceneMeshSet> meshes;
    std::vector<std::shared_ptr<RegisteredMesh>> uploads;
    std::size_t nextUpload = 0;
};
/// @brief 個別 Model Mesh にはその区画の球を、Model 全体には頂点から求めた半径を使う
[[nodiscard]] MeshSphere billboard_bounds(const SceneMeshEntry &a_mesh,
                                          std::optional<std::uint32_t> a_modelMeshIndex) noexcept;

/// @brief 明示した距離 LOD を使う場合、その最終段より手前に Billboard を持ち込まない
[[nodiscard]] float last_billboard_distance(const SceneMeshEntry &a_mesh, const SceneRenderViews &a_views) noexcept;

/// @brief Section 列を構成する元 Index の連続範囲を返す。Section 列は空でないことを前提とする
[[nodiscard]] MeshIndexRange section_index_range(std::span<const SceneMeshSection> a_sections) noexcept;

/// @brief 公開時に検証した ModelMesh が描画できる区画を借用する
[[nodiscard]] std::span<const SceneMeshSection> object_sections(const SceneMeshEntry &a_entry,
                                                                std::optional<std::uint32_t> a_modelMesh) noexcept;

/// @brief MeshPass が使用する全頂点 Stream と Index が揃っているか確認する
[[nodiscard]] bool has_geometry(const MeshData &a_mesh) noexcept;

/// @brief Slot の上書きを優先し、旧 MaterialComponent は default Slot のみに引き継ぐ
[[nodiscard]] std::optional<std::string_view> resolve_material(const RenderObjectData &a_object,
                                                               const SceneMeshSection *a_section) noexcept;

/// @brief 全定義を検証し、現在の世代と同一の Geometry は再利用する
[[nodiscard]] Result<SceneMeshUpdate> prepare_mesh_update(IMeshPool &a_pool, const sceneMeshSet &a_current,
                                                          std::span<const SceneMeshDesc> a_meshes);

/// @brief LOD を詰めた頂点と Index を一つの MeshPool 転送にまとめる
[[nodiscard]] Result<PreparedSceneMesh> prepare_scene_mesh(
    ID3D12Device &a_device, const MeshData &a_mesh, std::span<const MeshIndexRange> a_ranges, bool a_includeLod,
    bool a_includeMeshlets, std::stop_token a_stop = {}, const std::shared_ptr<dx12::SceneUploadBudget> &a_budget = {},
    std::span<const ModelLodLevel> a_levels = {});

/// @brief 起動や Editor で、すべての Copy 完了後に次の Mesh 世代を返す
[[nodiscard]] Result<std::shared_ptr<const sceneMeshSet>> prepare_meshes(dx12::DX12MeshPool &a_pool,
                                                                         const sceneMeshSet &a_current,
                                                                         std::span<const SceneMeshDesc> a_meshes,
                                                                         ID3D12Device &a_device,
                                                                         bool a_includeMeshlets);
} // namespace cue::dx12::scene_mesh

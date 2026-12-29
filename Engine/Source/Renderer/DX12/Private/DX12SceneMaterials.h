#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include <Assets/MaterialProperties.h>
#include <RHI/Command.h>
#include <RenderData/MaterialProgram.h>

#include "DX12TexturePool.h"

namespace cue
{
class JobSystem;
}

namespace cue::dx12
{
class DX12Backend;
struct SceneMaterialTransfer;

/// @brief StructuredBuffer の各要素の Layout と対応する描画値
struct SceneMaterialRecord final
{
    std::array<float, 4> baseColor;
    std::uint32_t textureIndex = 0;
    // 0 は従来の照明、1 は係数のみ、2 以上は Texture Slot + 1
    std::uint32_t metallicRoughnessBinding = 0;
    MetallicRoughness metallicRoughness;
    std::uint32_t alphaMode = 0;
    float alphaCutoff = 0.5f;
    std::uint32_t normalTexture = 0;
    std::uint32_t emissiveTexture = 0;
    std::uint32_t occlusionTexture = 0;
    SurfaceLayers layers;
    std::uint32_t anisotropyTexture = 0;
    std::uint32_t coatNormalTexture = 0;
    // Mip 診断用。幅と高さはそれぞれ下位と上位の 16 bit に格納する
    std::uint32_t textureExtent = 0;
    std::uint32_t textureLevels = 0;

    /// @brief GPU に渡すレコードに変更があるかを比較する
    bool operator==(const SceneMaterialRecord &) const = default;
};

/// @brief Material Buffer と Texture Table を固定し、参照する Frame が完了するまで所有する
struct SceneMaterialSet final
{
    std::map<std::string, std::uint32_t, std::less<>> ids;
    std::vector<SceneMaterialRecord> values;
    // 固定長テーブル直後の 16 バイト単位の命令データ。既存の Root SRV と同じ寿命を持つ
    std::vector<std::array<std::uint32_t, 4>> programData;
    std::map<std::uint32_t, std::vector<MaterialParameterBinding>> bindings;
    // 派生 Table の書き換え可能な 16 byte 行。オフセットは Table の先頭から数える
    std::vector<std::uint32_t> parameterRows;
    bool usesMaterialTime = false;
    std::shared_ptr<const DX12GpuResource> records;
    std::shared_ptr<const DX12TextureTable> textures;
    bool hasMetallicRoughness = false;
    bool hasMasked = false;
};

using materialRow = std::array<std::uint32_t, 4>;

/// @brief 公開する Snapshot 内の Slot を、検証済みの描画専用 ID に置き換える
void collect_material_instances(const SceneMaterialSet &a_set, RenderObjectData &a_object,
                                std::span<const SceneMeshSection> a_sections, std::vector<std::uint32_t> &a_sources,
                                std::vector<materialRow> &a_values);

/// @brief 同じ材質構成を使う Frame 間で読み取り専用の命令配置を共有する
struct SceneMaterialInstances final
{
    std::weak_ptr<const SceneMaterialSet> source;
    std::vector<std::uint32_t> sources;
    std::shared_ptr<const SceneMaterialSet> layout;

    /// @brief 元材質または複製する Slot 構成が変わったときだけ配置を再計算する
    [[nodiscard]] Result<void> prepare(const std::shared_ptr<const SceneMaterialSet> &a_source,
                                       std::vector<std::uint32_t> a_sources);
};

/// @brief GPU 完了を確認した Frame 枠にだけ書き込む。共有 Material の Default Buffer には触れない
struct FrameMaterialBuffer final
{
    std::weak_ptr<const SceneMaterialSet> layout;
    std::unique_ptr<DX12GpuResource> buffer;
    std::vector<materialRow> previous;

    /// @brief 初回に元の命令を配置し、以後は値が変わった行だけを差し替える
    [[nodiscard]] Result<void> update(ID3D12Device &a_device, const std::shared_ptr<const SceneMaterialSet> &a_set,
                                      std::span<const materialRow> a_values);
};

struct SceneAssetTransferCounts final
{
    std::uint64_t textures = 0;
    std::uint64_t materialBuffers = 0;
};

/// @brief Scene の非同期転送で予約中の容量と、その同時予約量のピーク
struct SceneAssetUploadUsage final
{
    std::uint64_t limitBytes = 0;
    std::uint64_t reservedBytes = 0;
    std::uint64_t peakReservedBytes = 0;
};

/// @brief Copy に提出した Material と、公開前の Texture Table およびその完了点
struct SceneMaterialUpdate final
{
    std::shared_ptr<const SceneMaterialSet> materials;
    commandCompletion completion;
    std::shared_ptr<SceneMaterialTransfer> transfer;

    /// @brief Copy の正常完了を確認した呼出側が、提出中だけ必要な参照を回収する
    void release_staging() noexcept;
    /// @brief Copy 完了済みの転送元を JobSystem に渡す。一時的な Queue 満杯では所有権を保って再試行する
    [[nodiscard]] Result<bool> retire_staging(JobSystem &a_jobs);
};

/// @brief SceneRenderer の DX12 検証で、Copy Queue に提出済みの転送数を確認する
[[nodiscard]] SceneAssetTransferCounts scene_asset_transfer_counts(const ISceneRenderer &a_renderer);
[[nodiscard]] SceneAssetUploadUsage scene_asset_upload_usage(const ISceneRenderer &a_renderer);

/// @brief 次の Material と転送元を準備する。専有する候補だけに書き込み、Queue は使わない
[[nodiscard]] Result<SceneMaterialUpdate> prepare_scene_materials(
    ID3D12Device &a_device, const DX12TexturePool &a_texturePool,
    const std::shared_ptr<const SceneMaterialSet> &a_previous, std::span<const SceneMaterialDesc> a_materials,
    bool a_keepUnusedTextures, std::stop_token a_stop = {}, const std::shared_ptr<SceneUploadBudget> &a_budget = {});

/// @brief Owner Thread で準備済みの資源を Copy Queue に提出する。成功した提出には完了点を保持する
[[nodiscard]] Result<void> submit_scene_materials(
    DX12Backend &a_backend, SceneMaterialUpdate &a_update, SceneAssetTransferCounts &a_transfers);

/// @brief 変更分を Copy Queue に提出し、旧世代を保ったまま完了点を返す
/// 正常完了まで Table を公開しない。参照がなくなった SRV を残すかは呼出側が選ぶ
[[nodiscard]] Result<SceneMaterialUpdate> submit_scene_materials(
    DX12Backend &a_backend, const DX12TexturePool &a_texturePool,
    const std::shared_ptr<const SceneMaterialSet> &a_previous,
    std::span<const SceneMaterialDesc> a_materials, SceneAssetTransferCounts &a_transfers, bool a_keepUnusedTextures,
    const std::shared_ptr<SceneUploadBudget> &a_budget = {});

/// @brief 変更した GPU 資源のみを転送し、Copy 完了後に新しい描画世代を返す
[[nodiscard]] Result<std::shared_ptr<const SceneMaterialSet>> create_scene_materials(
    DX12Backend &a_backend, const DX12TexturePool &a_texturePool,
    const std::shared_ptr<const SceneMaterialSet> &a_previous,
    std::span<const SceneMaterialDesc> a_materials, SceneAssetTransferCounts &a_transfers, bool a_keepUnusedTextures);
} // namespace cue::dx12

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <RHI/Command.h>

#include "DX12TexturePool.h"

namespace cue::dx12
{
class DX12Backend;
struct SceneMaterialTransfer;

/// @brief StructuredBuffer の各要素の Layout と対応する描画値
struct SceneMaterialRecord final
{
    std::array<float, 4> baseColor;
    std::uint32_t textureIndex = 0;

    /// @brief GPU に渡すレコードに変更があるかを比較する
    bool operator==(const SceneMaterialRecord &) const = default;
};

/// @brief Material Buffer と Texture Table を固定し、参照する Frame が完了するまで所有する
struct SceneMaterialSet final
{
    std::map<std::string, std::uint32_t, std::less<>> ids;
    std::vector<SceneMaterialRecord> values;
    std::shared_ptr<const DX12GpuResource> records;
    std::shared_ptr<const DX12TextureTable> textures;
};

struct SceneAssetTransferCounts final
{
    std::uint64_t textures = 0;
    std::uint64_t materialBuffers = 0;
};

/// @brief Copy に提出した Material と、公開前の Texture Table およびその完了点
struct SceneMaterialUpdate final
{
    std::shared_ptr<const SceneMaterialSet> materials;
    commandCompletion completion;
    std::shared_ptr<SceneMaterialTransfer> transfer;

    /// @brief Copy の正常完了を確認した呼出側が、提出中だけ必要な参照を回収する
    void release_staging() noexcept;
};

/// @brief SceneRenderer の DX12 検証で、Copy Queue に提出済みの転送数を確認する
[[nodiscard]] SceneAssetTransferCounts scene_asset_transfer_counts(const ISceneRenderer &a_renderer);

/// @brief 変更分を Copy Queue に提出し、旧世代を保ったまま完了点を返す
/// 正常完了まで Table を公開しない。参照がなくなった SRV を残すかは呼出側が選ぶ
[[nodiscard]] Result<SceneMaterialUpdate> submit_scene_materials(
    DX12Backend &a_backend, DX12TexturePool &a_texturePool, const std::shared_ptr<const SceneMaterialSet> &a_previous,
    std::span<const SceneMaterialDesc> a_materials, SceneAssetTransferCounts &a_transfers, bool a_keepUnusedTextures);

/// @brief 変更した GPU 資源のみを転送し、Copy 完了後に新しい描画世代を返す
[[nodiscard]] Result<std::shared_ptr<const SceneMaterialSet>> create_scene_materials(
    DX12Backend &a_backend, DX12TexturePool &a_texturePool, const std::shared_ptr<const SceneMaterialSet> &a_previous,
    std::span<const SceneMaterialDesc> a_materials, SceneAssetTransferCounts &a_transfers);
} // namespace cue::dx12

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <stop_token>
#include <string_view>
#include <vector>

#include <DX12/DX12GpuResource.h>
#include <SceneRender/SceneRenderer.h>

#include "DX12SceneUploadBudget.h"

namespace cue::dx12
{
// 0 は未指定のために予約する。拡張 Variant が利用できる場合だけ枠を広げる
inline constexpr std::uint32_t k_sceneTextureCount = 128;
inline constexpr std::uint32_t k_extendedSceneTextureCount = 256;

/// @brief Texture Pool 内の Slot と、その Slot が参照する GPU 資源の世代
struct DX12TextureHandle final
{
    std::uint32_t slot = 0;
    std::uint64_t generation = 0;
};

struct DX12SceneTexture final
{
    std::shared_ptr<const TextureResource> source;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::uint64_t generation = 0;
    std::uint64_t residentBytes = 0;
};

/// @brief Frame ごとに固定される SRV Heap と、各 SRV が参照する Texture の所有権
struct DX12TextureTable final
{
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    std::uint32_t slotCount = k_sceneTextureCount;
    std::array<std::shared_ptr<const DX12SceneTexture>, k_extendedSceneTextureCount> slots{};
    std::uint64_t residentBytes = 0;

    /// @brief Table 内で同じ Asset ID に対応する Texture の世代を取得する
    [[nodiscard]] DX12TextureHandle find(std::string_view a_assetId) const noexcept;
    /// @brief Handle の世代を確認して、Shader へ渡す SRV Slot に変換する
    [[nodiscard]] std::uint32_t shader_index(DX12TextureHandle a_handle) const noexcept;
};

/// @brief 固定 Table に対応する SRV を連続した Descriptor 領域へ書き込む
/// 呼出側は slotCount 個分の領域を確保し、Texture と Descriptor を GPU の参照完了まで保持する
void write_scene_texture_descriptors(ID3D12Device &a_device, const DX12TextureTable &a_table,
                                     D3D12_CPU_DESCRIPTOR_HANDLE a_start) noexcept;

/// @brief 同じ Heap の末尾に Cube SRV を設定する。nullptr はバインド可能な Null Cube
void write_scene_environment_descriptor(ID3D12Device &a_device, ID3D12Resource *a_cube,
                                        D3D12_CPU_DESCRIPTOR_HANDLE a_slot) noexcept;

/// @brief Copy Queue に提出する Texture と、その提出完了まで必要な Upload Buffer
struct DX12TextureUpload final
{
    std::shared_ptr<const DX12SceneTexture> destination;
    std::unique_ptr<DX12GpuResource> staging;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;

    /// @brief Upload Buffer からの Copy を記録する。完了まで呼出側が両資源を保持する
    void record(ID3D12GraphicsCommandList &a_list) const;
};

struct DX12TextureUpdate final
{
    SceneUploadReservation reservation;
    std::shared_ptr<const DX12TextureTable> table;
    std::vector<DX12TextureUpload> uploads;
};

/// @brief Material の 2D SRV Table と独立した Cubemap の描画世代
struct DX12SceneSkybox final
{
    std::shared_ptr<const DX12SceneTexture> texture;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
};

/// @brief Cubemap の提出が完了するまで転送元と予約量を保持する
struct DX12SkyboxUpload final
{
    SceneUploadReservation reservation;
    std::shared_ptr<const DX12SceneSkybox> skybox;
    DX12TextureUpload upload;
};

using sceneTextureSources = std::map<std::string_view, std::shared_ptr<const TextureResource>, std::less<>>;

/// @brief 同じ Asset ID の Texture が GPU に同じ内容で登録済みかを判定する
[[nodiscard]] bool same_scene_texture(const TextureResource &a_left, const TextureResource &a_right) noexcept;

/// @brief Scene の Texture を Asset ID と画素データで照合し、変更資源だけを転送対象にする
/// Asset 更新を行う Owner Thread から利用する。描画には固定した Table を共有する
class DX12TexturePool final
{
public:
    /// @brief 現行 Table の GPU Texture の常駐上限を設定する。0 は Texture を許可しない
    explicit DX12TexturePool(std::uint64_t a_budgetBytes = k_textureDataByteLimit,
                             bool a_useExtendedTable = false) noexcept;
    /// @brief Heap と描画 Root Signature の共通 Slot 数を返す
    [[nodiscard]] std::uint32_t slot_count() const noexcept
    {
        return m_slotCount;
    }
    /// @brief 候補用の Pool コピーから変更のある Texture と次の Table を準備できる
    /// 現行 Pool と共有する Table は読み取り専用。取消時は候補の所有資源を戻す
    [[nodiscard]] Result<DX12TextureUpdate> prepare(ID3D12Device &a_device, const sceneTextureSources &a_sources,
        bool a_clearCache, std::stop_token a_stop = {}, const std::shared_ptr<SceneUploadBudget> &a_budget = {}) const;

    /// @brief 公開 Frame の Table を使い、Material と共有する常駐予算の残量を求める
    [[nodiscard]] std::uint64_t skybox_budget(const DX12TextureTable *a_materials) const noexcept;
    /// @brief Cubemap の全 Face と Mip の転送元、および独立した Cube SRV を準備する
    /// 呼出側は Graphics 提出の完了まで転送元を保持する
    [[nodiscard]] Result<DX12SkyboxUpload> prepare_skybox(ID3D12Device &a_device,
        std::shared_ptr<const TextureResource> a_source, std::uint64_t a_residentBudgetBytes,
        const std::shared_ptr<SceneUploadBudget> &a_budget) const;
    /// @brief Copy 完了後に次の Table を採用する。停止時は nullptr で所有権を返す
    void publish(std::shared_ptr<const DX12TextureTable> a_table) noexcept;

private:
    std::shared_ptr<const DX12TextureTable> m_table;
    std::uint64_t m_budgetBytes = k_textureDataByteLimit;
    const std::uint32_t m_slotCount;
    std::uint64_t m_generation = 0;
};
} // namespace cue::dx12

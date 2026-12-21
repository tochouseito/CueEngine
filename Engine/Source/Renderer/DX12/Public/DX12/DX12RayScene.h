#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <d3d12.h>

#include <DX12/DX12GpuResource.h>
#include <RHI/PipelineManager.h>

namespace cue::dx12
{
class DX12GpuCommandContext;
class DX12PipelineManager;

/// @brief 一つの不透明三角形集合。統合 VB／IB の一部を Byte 単位の先頭位置で借用する
/// 各 Index は指定した位置を起点とするローカル値。範囲内であることは Mesh 生成側で保証する
struct DX12RayGeometry final
{
    ID3D12Resource *positions = nullptr;
    ID3D12Resource *indices = nullptr;
    std::uint64_t vertexOffset = 0;
    std::uint64_t indexOffset = 0;
    std::uint32_t vertexCount = 0;
    std::uint32_t indexCount = 0;
    std::uint32_t vertexStride = 12;
    DXGI_FORMAT indexFormat = DXGI_FORMAT_R16_UINT;
};

/// @brief 同一 Geometry を複数配置するための変換、識別番号、可視マスク
struct DX12RayInstance final
{
    std::uint32_t geometry = 0;
    std::uint32_t id = 0;
    std::uint8_t mask = 0xff;
    // CueEngine の行ベクトル規約で指定する。末尾の列は常に 0,0,0,1
    std::array<std::array<float, 4>, 4> world{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};
    bool masked = false;
};

/// @brief 静的 Geometry の BLAS と配置済み TLAS をまとめて所有し、Inline RayQuery に提供する
class DX12RayScene final : public std::enable_shared_from_this<DX12RayScene>
{
    struct CreateToken final
    {
    };

  public:
    /// @brief build の内部でのみ未構築の集合を生成する
    explicit DX12RayScene(CreateToken) noexcept {}
    DX12RayScene(const DX12RayScene &) = delete;
    DX12RayScene &operator=(const DX12RayScene &) = delete;

    /// @brief Graphics／Compute List に構築を一括記録し、作業領域と入力を GPU 完了まで保持する
    /// VB／IB は NON_PIXEL_SHADER_RESOURCE を含む State で渡す。呼出側は構築完了まで領域を上書きしない
    /// 別 Queue で参照するときは構築側の Fence を待つ。同一 List 内の順序は内部の UAV Barrier で保証する
    [[nodiscard]] static Result<std::shared_ptr<const DX12RayScene>> build(
        DX12GpuCommandContext &a_command, std::span<const DX12RayGeometry> a_geometries,
        std::span<const DX12RayInstance> a_instances);

    /// @brief 同数の配置を別の TLAS に更新する。元の構造と BLAS を先行 Frame からも参照できる
    [[nodiscard]] Result<std::shared_ptr<const DX12RayScene>> refit(
        DX12GpuCommandContext &a_command, std::span<const DX12RayInstance> a_instances) const;

    /// @brief bind_compute 済みの Pipeline で指定した Root SRV に TLAS を設定し、GPU 完了まで保持する
    [[nodiscard]] Result<void> bind_compute(DX12GpuCommandContext &a_command, DX12PipelineManager &a_manager,
                                            PipelineStateHandle a_pipeline, std::uint32_t a_parameter) const;

    /// @brief Graphics Pass の Root SRV に渡す構築済み TLAS。GPU の最終参照まで Scene の保持が必要
    [[nodiscard]] const DX12GpuResource &top_level() const noexcept
    {
        return *m_structures.back();
    }

  private:
    // 最後の要素が TLAS。残りの各 BLAS は TLAS と同じ期間だけ生存させる
    std::vector<std::shared_ptr<DX12GpuResource>> m_structures;
    std::uint32_t m_instanceCount = 0;

    /// @brief 初回と差分更新で Instance の変換・転送・同期を共用する
    [[nodiscard]] static Result<std::shared_ptr<const DX12RayScene>> build_internal(
        DX12GpuCommandContext &a_command, std::span<const DX12RayGeometry> a_geometries,
        std::span<const DX12RayInstance> a_instances, const DX12RayScene *a_previous);
};
} // namespace cue::dx12

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include <DX12/DX12GpuResource.h>
#include <RHI/PipelineManager.h>
#include <RHI/RenderDevice.h>

namespace cue::dx12
{
class DX12GpuCommandContext;
class DX12PipelineManager;
class DX12RenderDevice;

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
/// @brief Auto は Inline を優先し、DXR 1.0 では DispatchRays を使用する。非対応なら描画を追加しない
enum class DX12RayQueryPath
{
    Auto,
    Disabled,
    Inline,
    DispatchRays
};

/// @brief 一つの TLAS と同じ入出力規約を両方式で共有する最近接の三角形検索
class DX12RayQueryPipeline final : public std::enable_shared_from_this<DX12RayQueryPipeline>
{
    struct CreateToken final
    {
    };
    friend class DX12PipelineManager;

  public:
    /// @brief create が初期化を終えるまで GPU 実体は空のままにする
    explicit DX12RayQueryPipeline(CreateToken) noexcept {}

    /// @brief 非対応と Software Adapter での DXR 実行を避け、強制指定では暗黙に別方式を使わない
    [[nodiscard]] static DX12RayQueryPath select_path(const RenderDeviceInfo &a_info, bool a_software,
                                                       DX12RayQueryPath a_request = DX12RayQueryPath::Auto) noexcept;
    /// @brief 対応する形式のみをコンパイルする。非対応時は Disabled を返す
    [[nodiscard]] static Result<std::shared_ptr<DX12RayQueryPipeline>> create(
        DX12RenderDevice &a_device, DX12PipelineManager &a_manager,
        DX12RayQueryPath a_request = DX12RayQueryPath::Auto);
    /// @brief 実際に使用する経路を返す
    [[nodiscard]] DX12RayQueryPath path() const noexcept
    {
        return m_path;
    }

    /// @brief 36 Byte の SceneRay 配列から最寄りの Instance ID を uint32 に出力する
    /// 入力は NON_PIXEL_SHADER_RESOURCE、出力は UNORDERED_ACCESS。遷移と内容の上書きは呼出側で同期する
    [[nodiscard]] Result<void> dispatch(DX12GpuCommandContext &a_command, const DX12RayScene &a_scene,
                                        DX12GpuResource &a_input, DX12GpuResource &a_output,
                                        std::uint32_t a_count) const;

  private:
    /// @brief DXIL Library から RayGen・Miss・ClosestHit を作成し、専用の Shader Table を保持する
    [[nodiscard]] Result<void> build_dispatch(ID3D12Device &a_device, D3D12_SHADER_BYTECODE a_shader);

    DX12RayQueryPath m_path = DX12RayQueryPath::Disabled;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_compute;
    Microsoft::WRL::ComPtr<ID3D12StateObject> m_state;
    std::unique_ptr<DX12GpuResource> m_table;
};
} // namespace cue::dx12

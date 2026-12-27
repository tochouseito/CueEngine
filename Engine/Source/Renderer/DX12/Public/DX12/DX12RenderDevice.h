#pragma once

#include <memory>
#include <mutex>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <Foundation/Result.h>
#include <RHI/RenderDevice.h>

namespace cue::dx12
{
class DX12FrameGraphCache;

/// @brief 所有元の Device が喪失を確定した場合だけ、停止時に未完了の GPU 資源を破棄できる
[[nodiscard]] inline bool is_device_removed(ID3D12Device *a_device) noexcept
{
    return a_device && FAILED(a_device->GetDeviceRemovedReason());
}

/// @brief Device 作成時に優先する Adapter の種類
enum class AdapterSelection
{
    HardwarePreferred,
    Warp,
    // 省電力順の Hardware だけを試し、WARP へは Fallback しない
    HardwareMinimumPower,
    // 高性能順の実 GPU だけを試し、製品起動時の暗黙の WARP 移行を防ぐ
    HardwareOnly,
};

/// @brief DXGI Factory、Adapter、D3D12 Device を一意所有する
///
/// create 成功後にのみ公開する。取得した COM Pointer は本体の破棄まで借用できる
/// 生成と破棄は呼出側で同期し、Device の利用中に本体を破棄しない
class DX12RenderDevice final : public IRenderDevice
{
    struct CreateToken final
    {
    };

public:
    /// @brief create だけが生成できる中間状態を構築する
    explicit DX12RenderDevice(CreateToken);

    /// @brief Hardware を高性能順で選び、対応 Device がなければ WARP を試す
    ///
    /// 標準 Shader に必要な SM 6.0 が確認できない Adapter は採用しない
    /// Warp 指定時は Hardware を試さず WARP を選ぶ
    /// HardwareOnly 指定時は高性能順で Hardware を選び、未対応なら失敗する
    /// HardwareMinimumPower 指定時は省電力順で Hardware を選び、未対応なら失敗する
    /// 失敗時は部分生成した COM Resource を公開せず、HRESULT を Error に保持する
    [[nodiscard]] static Result<std::unique_ptr<DX12RenderDevice>> create(
        AdapterSelection a_selection = AdapterSelection::HardwarePreferred);

    /// @brief 所有する DXGI と D3D12 の参照を解放する
    ~DX12RenderDevice() override = default;

    DX12RenderDevice(const DX12RenderDevice&) = delete;
    DX12RenderDevice& operator=(const DX12RenderDevice&) = delete;

    /// @brief Device を本体の生存中だけ借用する
    [[nodiscard]] ID3D12Device* device() const noexcept;

    /// @brief Factory を本体の生存中だけ借用する
    [[nodiscard]] IDXGIFactory6* factory() const noexcept;

    /// @brief 選択した Adapter を本体の生存中だけ借用する
    [[nodiscard]] IDXGIAdapter1* adapter() const noexcept;

    /// @brief 選択した Adapter が WARP か返す
    [[nodiscard]] bool is_warp() const noexcept;

    /// @brief RHI 契約で Software Adapter の選択結果を返す
    [[nodiscard]] bool is_software_adapter() const noexcept override;

    /// @brief DXGI Adapter と D3D12 Device の取得結果を RHI の所有値へ変換する
    [[nodiscard]] Result<RenderDeviceInfo> query_info() const override;

    /// @brief 指定 Node の現在予算を問い合わせ、非対応や Device 喪失は Error として区別する
    [[nodiscard]] Result<VideoMemoryBudget> query_memory_budget(VideoMemorySegment a_segment,
                                                                std::uint32_t a_nodeIndex = 0) const override;

    /// @brief Device 生成に成功した最高の Feature Level を返す
    [[nodiscard]] D3D_FEATURE_LEVEL feature_level() const noexcept;

private:
    Microsoft::WRL::ComPtr<IDXGIFactory6> m_factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> m_adapter;
    Microsoft::WRL::ComPtr<ID3D12Device> m_device;
    bool m_isWarp = false;
    D3D_FEATURE_LEVEL m_featureLevel = {};
    GraphicsVersion m_shaderModel;

    // Device をまたぐ配置再利用を禁止し、本体より先に未使用の Heap を解放する
    friend class DX12FrameGraphResources;
    std::mutex m_graphCacheMutex;
    std::shared_ptr<DX12FrameGraphCache> m_graphCache;
};
} // namespace cue::dx12

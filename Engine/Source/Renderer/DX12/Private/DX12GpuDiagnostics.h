#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include <DX12/DX12GpuResource.h>
#include <FrameGraph/FrameGraphBuilder.h>

namespace cue::dx12
{
/// @brief 描画枠単位で所有する診断用資源。完了確認は MainFrameGraph の既存 Fence に従う
class DX12GpuDiagnostics final
{
  public:
    /// @brief 一つの Pass 専用の出力先を確保して先頭の件数を初期化する
    [[nodiscard]] Result<D3D12_GPU_VIRTUAL_ADDRESS> begin(ID3D12Device &a_device, ID3D12GraphicsCommandList &a_list,
                                                          std::uint32_t a_pass);
    /// @brief 診断を記録した Pass の後で Readback を予約し、次回用に COMMON へ戻す
    void finish_pass(ID3D12GraphicsCommandList &a_list) noexcept;
    /// @brief 設定された Frame だけ Present 直前の表示画像を読み戻す
    void capture(ID3D12Device &a_device, ID3D12GraphicsCommandList &a_list, ID3D12Resource &a_backBuffer);
    /// @brief この枠が実際に提出されたことを記録する
    void submitted() noexcept;
    /// @brief 枠の再利用直前か停止時、完了を確認した後にだけ呼ぶ
    void collect(const FrameGraphPlan &a_plan) noexcept;

  private:
    struct Stream final
    {
        std::unique_ptr<DX12GpuResource> output;
        std::unique_ptr<DX12GpuResource> readback;
        std::uint32_t pass = 0;
    };
    // Queue 間の完了待ちが不要なよう、Pass ごとに別の UAV を利用する
    std::array<Stream, 8> m_streams;
    std::unique_ptr<DX12GpuResource> m_reset;
    std::size_t m_count = 0;
    bool m_recording = false;
    bool m_submitted = false;
    std::uint64_t m_frame = 0;
#if defined(CUE_ENABLE_TRACYX)
    std::unique_ptr<DX12GpuResource> m_image;
    std::vector<std::uint32_t> m_pixels;
    std::uint64_t m_connection = 0;
    std::uint64_t m_serial = 0;
    std::uint32_t m_pitch = 0;
    std::uint32_t m_sourceWidth = 0;
    std::uint16_t m_width = 0;
    std::uint16_t m_height = 0;
    bool m_isBgra = false;
    bool m_connected = false;
#endif
};
} // namespace cue::dx12

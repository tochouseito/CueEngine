#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <d3d12.h>

#include <Foundation/Result.h>
#include <FrameGraph/FrameGraphBuilder.h>
#include <RHI/Command.h>


namespace cue::dx12
{
class DX12GpuResource;
struct DX12FrameGraphSlot;
class DX12RenderDevice;

/// @brief FrameGraph の一時 Resource と初回使用前の Aliasing Barrier を所有する
///
/// 一つの Graph Plan を一つの直列 Queue で実行する前提。外部 Resource は所有しない
/// 一時資源は Alias Slot ごとに一括所有し、GPU 完了後に同一 Device 内で再利用する
/// 共通の Resource と Barrier は shutdown まで、可変 Buffer は次回の増設まで有効
class DX12FrameGraphResources final
{
    struct CreateToken final
    {
    };

public:
    /// @brief create の内部でだけ空の所有者を構築する
    explicit DX12FrameGraphResources(CreateToken) noexcept;

    /// @brief Alias Slot ごとに一つの Placed 領域を確保して Resource を作る
    ///
    /// 途中失敗では全 Resource を解放し、部分生成物を公開しない
    [[nodiscard]] static Result<std::unique_ptr<DX12FrameGraphResources>> create(
        DX12RenderDevice& a_device, const FrameGraphPlan& a_plan,
        std::uint64_t a_reuseBudgetBytes = 16ull * 1024 * 1024);

    /// @brief Resize で不要になった回収済みの一時 Resource を破棄する。使用中の枠は保持する
    static void clear_reuse_cache(DX12RenderDevice& a_device);

    /// @brief 登録済み GPU 作業を待ってから Resource を解放する
    ~DX12FrameGraphResources();

    DX12FrameGraphResources(const DX12FrameGraphResources&) = delete;
    DX12FrameGraphResources& operator=(const DX12FrameGraphResources&) = delete;

    /// @brief 論理 Handle に対応する一時 Resource を借用する
    ///
    /// 別 Graph、外部 Resource、不正な Handle では nullptr を返す
    [[nodiscard]] DX12GpuResource* resource(FrameGraphResourceHandle a_handle) const noexcept;

    /// @brief この GPU 枠の完了後に、記録する Frame に必要な可変 Buffer を確保する
    /// 失敗した場合は新しい Buffer を公開せず、次の記録まで既存の容量を保持する
    [[nodiscard]] Result<void> prepare_buffers(const FrameGraphPlan& a_plan);

    /// @brief 回収済み Buffer の保持予算を変更し、超過分を古い順に解放する。0 で保持しない
    void set_reuse_budget(std::uint64_t a_bytes) noexcept;

    /// @brief Fence 完了後に再利用を待つ実メモリの見積りを返す
    [[nodiscard]] std::uint64_t cached_buffer_bytes() const noexcept;

    /// @brief Pass の最初の Resource 使用前に記録する Barrier 群を借用する
    [[nodiscard]] std::span<const D3D12_RESOURCE_BARRIER> barriers_before_pass(std::size_t a_passIndex) const noexcept;

    /// @brief 作成時の Plan と同じ Build 結果か確認する
    [[nodiscard]] bool matches_plan(const FrameGraphPlan& a_plan) const noexcept;

    /// @brief 同じ Queue で直列に実行した最後の GPU 提出の完了点を登録する
    ///
    /// GPU 提出直後、Resource を破棄する前に毎回呼ぶ。異なる Queue の完了点は混在させない
    /// 失敗時は所有状態を維持する
    [[nodiscard]] Result<void> mark_submitted(std::shared_ptr<ICommandCompletion> a_completion);

    /// @brief GPU 完了を待って Resource と Heap を解放する
    ///
    /// Wait 失敗時は Resource を保持し、後から再試行できる
    [[nodiscard]] Result<void> shutdown();

private:
    /// @brief 枠内で待機中の可変 Buffer のみを解放する
    void trim_buffers(std::uint64_t a_bytes) noexcept;

    std::vector<std::unique_ptr<DX12FrameGraphSlot>> m_slots;
    std::vector<DX12GpuResource*> m_poolResources;
    DX12RenderDevice* m_device = nullptr;
    std::vector<std::uint32_t> m_growingIndices;
    std::vector<std::unique_ptr<DX12GpuResource>> m_growingBuffers;
    struct CachedBuffer final
    {
        std::unique_ptr<DX12GpuResource> resource;
        std::uint64_t allocationBytes = 0;
    };
    std::vector<CachedBuffer> m_cachedBuffers;
    std::uint64_t m_reuseBudget = 16ull * 1024 * 1024;
    std::uint64_t m_cachedBytes = 0;
    std::vector<std::vector<D3D12_RESOURCE_BARRIER>> m_barriers;
    std::shared_ptr<ICommandCompletion> m_completion;
    std::uint64_t m_graphId = 0;
    std::uint64_t m_planId = 0;
    bool m_isClosed = false;
};
} // namespace cue::dx12

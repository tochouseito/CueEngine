#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include <DX12/DX12Contexts.h>
#include <DX12/DX12FrameGraphExecutor.h>
#include <DX12/DX12ViewManager.h>
#include <Foundation/Result.h>
#include <FrameGraph/FrameGraphBuilder.h>
#include <FrameGraph/FrameGraphPerformance.h>
#include <Profiler/Profiler.h>
#include <RHI/Command.h>

namespace cue::dx12
{
class DX12FrameGraphResources;
class DX12GpuResource;
class DX12RenderDevice;

/// @brief 枠数と借用 RTV の論理 Resource を指定する
struct DX12FrameGraphFramesConfig final
{
    std::uint32_t frameCount = 2;
    FrameGraphResourceHandle borrowedRtvResource;
    bool collectPipelineStatistics = false;
    std::optional<std::uint64_t> reuseBudgetBytes;
};

/// @brief 最後に成功した一枠の外部 Texture 検証と実際の Descriptor 書き込み件数
struct DX12ImportedViewStats final
{
    std::size_t reused = 0;
    std::size_t validated = 0;
    std::size_t writes = 0;
};

/// @brief Graph の一時 Texture と View を描画枠ごとに所有する
///
/// Context の参照先は shutdown より長く生存させる。操作は一つの制御 Thread で直列化する
/// 枠の再利用前に begin_frame で前回 GPU 完了を待つ
class DX12FrameGraphFrames final
{
    struct CreateToken final
    {
    };

  public:
    /// @brief create の内部でだけ未生成状態を構築する
    explicit DX12FrameGraphFrames(CreateToken) noexcept;

    /// @brief 同じ Plan から枠ごとに独立した Resource と必要な View を作る
    ///
    /// 途中失敗では生成済みの枠と Descriptor を回収し、部分生成物を公開しない
    /// a_profiler は描画枠の停止まで借用する。未指定なら内部に記録先を所有する
    [[nodiscard]] static Result<std::unique_ptr<DX12FrameGraphFrames>> create(const DX12ResourceContext &a_resources,
                                                                              const FrameGraphPlan &a_plan,
                                                                              DX12FrameGraphFramesConfig a_config = {},
                                                                              Profiler *a_profiler = nullptr);

    /// @brief GPU 完了後に枠の Resource と Descriptor を回収する
    ~DX12FrameGraphFrames();

    DX12FrameGraphFrames(const DX12FrameGraphFrames &) = delete;
    DX12FrameGraphFrames &operator=(const DX12FrameGraphFrames &) = delete;

    /// @brief 次の記録前に同じ枠の前回 GPU 作業を待つ
    /// a_fenceWait は呼出中だけ借用し、未完了を検出した場合の待機区間だけを返す
    [[nodiscard]] Result<void> begin_frame(std::uint32_t a_frameIndex,
                                            std::optional<std::chrono::nanoseconds> *a_fenceWait = nullptr);

    /// @brief 再利用する枠の完了だけを非待機で確認する。begin_frame と同じ Thread で直列化する
    [[nodiscard]] Result<bool> is_frame_ready(std::uint32_t a_frameIndex) const;

    /// @brief Queue ごとの Timestamp 対応を返す。Copy は Device capability に従う
    [[nodiscard]] bool timestamp_supported(QueueType a_type) const noexcept;

    /// @brief 今回の記録 Queue の Timestamp 周波数を描画枠に保存する
    void set_timestamp_frequency(std::uint32_t a_frameIndex, QueueType a_type, std::uint64_t a_frequency,
                                 std::uint64_t a_queueIdentity = 0) noexcept;

    /// @brief Pass 本体の前後で Query を記録する。未対応 Queue では計測しない
    void begin_pass(std::uint32_t a_frameIndex, std::size_t a_passIndex, ID3D12GraphicsCommandList &a_list) noexcept;
    /// @brief 終了 Timestamp と当該二点だけの Readback を同じ Queue へ記録する
    void end_pass(std::uint32_t a_frameIndex, std::size_t a_passIndex, ID3D12GraphicsCommandList &a_list) noexcept;

    /// @brief begin_frame で GPU 完了後に取得できた計測があるか返す
    [[nodiscard]] bool has_gpu_sample(std::uint32_t a_frameIndex) const noexcept;

    /// @brief D3D12 の描画区間を使用するかを Graph 作成時の照会結果から返す
    [[nodiscard]] bool supports_native_render_pass() const noexcept
    {
        return m_supportsNativePass;
    }

    /// @brief 記録開始時の接続状態を使って枠内の計測有無を統一する
    [[nodiscard]] bool captures_statistics(std::uint32_t a_frameIndex) const noexcept;

    /// @brief Page ごとの件数と任意の Meshlet 出力数を同じ Pass の終了時に転送する
    [[nodiscard]] Result<void> capture_draws(std::uint32_t a_frameIndex, std::uint32_t a_passIndex,
                                            ID3D12Resource &a_counts, std::uint32_t a_pages,
                                            std::uint32_t a_candidates, ID3D12Resource *a_meshletOutput);
    /// @brief GPU 完了済みの計測結果を Owner Thread で複写する
    [[nodiscard]] std::span<const GpuPassTiming> gpu_timings(std::uint32_t a_frameIndex) const noexcept;

    /// @brief 今回借用した外部 Texture を検証し、予約済み View を記録前に設定する
    ///
    /// begin_frame 後に呼ぶ。外部 Resource と借用 RTV は Command 提出まで呼出側が維持する
    [[nodiscard]] Result<void> prepare_imported_views(std::uint32_t a_frameIndex, const FrameGraphPlan &a_plan,
                                                      std::span<const DX12FrameGraphExternalResource> a_external,
                                                      D3D12_CPU_DESCRIPTOR_HANDLE a_borrowedRtv = {});

    /// @brief Owner Thread で指定枠の直近の記録結果を取得する。範囲外は空の統計を返す
    [[nodiscard]] DX12ImportedViewStats imported_view_stats(std::uint32_t a_frameIndex) const noexcept
    {
        return a_frameIndex < m_frames.size() ? m_frames[a_frameIndex].importStats : DX12ImportedViewStats{};
    }

    /// @brief 提出済み Graph の GPU 完了点を枠へ登録する
    [[nodiscard]] Result<void> mark_submitted(std::uint32_t a_frameIndex,
                                              std::shared_ptr<ICommandCompletion> a_completion);

    /// @brief 論理 Handle に対応する指定枠の一時 Resource を借用する
    [[nodiscard]] DX12GpuResource *resource(std::uint32_t a_frameIndex,
                                            FrameGraphResourceHandle a_handle) const noexcept;

    /// @brief 指定枠の Graph Resource 表を借用する
    [[nodiscard]] DX12FrameGraphResources *graph_resources(std::uint32_t a_frameIndex) const noexcept;

    /// @brief 枠と論理 Handle に対応する RTV を返す
    [[nodiscard]] Result<D3D12_CPU_DESCRIPTOR_HANDLE> rtv(std::uint32_t a_frameIndex,
                                                          FrameGraphResourceHandle a_handle) const;

    /// @brief 枠と Depth Texture に対応する DSV を返す
    [[nodiscard]] Result<D3D12_CPU_DESCRIPTOR_HANDLE> dsv(std::uint32_t a_frameIndex,
                                                          FrameGraphResourceHandle a_handle) const;

    /// @brief 枠と論理 Handle に対応する Shader 可視 SRV を返す
    [[nodiscard]] Result<D3D12_GPU_DESCRIPTOR_HANDLE> srv(std::uint32_t a_frameIndex,
                                                          FrameGraphResourceHandle a_handle) const;

    /// @brief SRV を Command List に設定する Heap を借用する
    [[nodiscard]] ID3D12DescriptorHeap *srv_heap() const noexcept;

    /// @brief 描画枠の個数を返す
    [[nodiscard]] std::size_t frame_count() const noexcept;

    /// @brief 全枠の GPU 完了を待って Resource と Descriptor を解放する
    ///
    /// 待機失敗時は所有状態を維持し、再試行できる
    [[nodiscard]] Result<void> shutdown();

  private:
    struct Views final
    {
        DX12ViewHandle rtv;
        DX12ViewHandle srv;
        DX12ViewHandle dsv;
        std::optional<D3D12_CPU_DESCRIPTOR_HANDLE> borrowedRtv;
        bool isImported = false;
        bool needsRtv = false;
        bool needsSrv = false;
        bool needsDsv = false;
        bool isPrepared = false;
        // Plan、View 設定、Descriptor 世代は枠の生成時から破棄まで不変。Pointer 単独では再利用しない
        ID3D12Resource *cachedResource = nullptr;
        std::uint64_t cachedGeneration = 0;
        std::optional<std::size_t> bindingIndex;
        bool canReuse = false;
    };

    struct DrawReadback final
    {
        std::unique_ptr<DX12GpuResource> buffer;
        ID3D12Resource *counts = nullptr;
        ID3D12Resource *meshletOutput = nullptr;
        bool hasMeshletOutput = false;
        std::uint32_t pages = 0;
        std::uint32_t candidates = 0;
        std::int64_t commands = -1;
    };

    struct Frame final
    {
        std::unique_ptr<DX12FrameGraphResources> graph;
        std::vector<Views> views;
        DX12ImportedViewStats importStats;
        std::shared_ptr<ICommandCompletion> completion;
        std::array<Microsoft::WRL::ComPtr<ID3D12QueryHeap>, 3> queries;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 3> timestampReadbacks;
        Microsoft::WRL::ComPtr<ID3D12QueryHeap> pipelineQueries;
        Microsoft::WRL::ComPtr<ID3D12Resource> pipelineReadback;
        std::vector<bool> recordedStatistics;
        std::vector<DrawReadback> drawReadbacks;
        bool captureStatistics = false;
        std::array<std::uint64_t, 3> frequencies{};
#if defined(CUE_ENABLE_TIMING_TRACE)
        std::array<std::uint64_t, 3> queueIdentities{};
#endif
#if defined(CUE_ENABLE_TIMING_TRACE) || defined(CUE_ENABLE_TRACYX)
        std::uint64_t logicalFrame = 0;
#endif
        std::vector<bool> recordedPasses;
        std::vector<GpuPassTiming> timings;
        bool hasGpuSample = false;
    };

    /// @brief 同じ Graph の一時 Resource Handle か確認する
    [[nodiscard]] bool owns(std::uint32_t a_frameIndex, FrameGraphResourceHandle a_handle) const noexcept;

#if defined(CUE_ENABLE_TRACYX)
    struct TracyGraph;
    std::unique_ptr<TracyGraph> m_tracyGraph;
#endif
    std::unique_ptr<Profiler> m_ownedProfiler;
    std::vector<Frame> m_frames;
    DX12ViewManager *m_viewManager = nullptr;
    DX12RenderDevice *m_device = nullptr;
    FrameGraphResourceHandle m_borrowedRtvResource;
    std::uint64_t m_graphId = 0;
    bool m_isClosed = false;
    std::vector<ProfileMetric> m_passTimings;
    std::array<bool, 3> m_timestampSupported{true, true, false};
    bool m_collectPipelineStatistics = false;
    bool m_supportsNativePass = false;
    bool m_supportsMeshStatistics = false;
};
} // namespace cue::dx12

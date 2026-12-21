#include <DX12/DX12MainFrameGraph.h>

#include <Profiler/TimingTrace.h>
#include <Profiler/TransferTrace.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12FrameGraphContext.h>
#include <DX12/DX12FrameGraphExecutor.h>
#include <DX12/DX12FrameGraphFrames.h>
#include <DX12/DX12FrameGraphResources.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12RenderDevice.h>
#include <DX12/DX12SwapChain.h>
#include <Passes/MainFrameGraph.h>
#include <Platform/Diagnostics.h>
#include <RHI/CommandCompletion.h>

#include "DX12GpuDiagnostics.h"

namespace cue::dx12
{
/// @brief ドライバーが機能を拒否し得る HRESULT に限る。Device Lost やメモリ不足を代替経路で隠さない
bool can_retry_graph_setup(const Error &a_error) noexcept
{
    const auto code = a_error.nativeCode;
    return a_error.category == ErrorCategory::PlatformFailure &&
           (code == DXGI_ERROR_UNSUPPORTED || code == E_NOINTERFACE || code == E_NOTIMPL ||
            code == E_INVALIDARG || code == DXGI_ERROR_INVALID_CALL || code == E_FAIL);
}

/// @brief Factory が成功するまで所有状態を公開しない
DX12MainFrameGraph::DX12MainFrameGraph(CreateToken) noexcept
{
}

/// @brief 旧 Pass 契約に従って Clear、追加 Pass、表示 Pass を組み立てる
Result<std::unique_ptr<DX12MainFrameGraph>> DX12MainFrameGraph::create(const DX12ResourceContext &a_resources,
                                                                       DX12SwapChain &a_swapChain,
                                                                       DX12MainFrameGraphConfig a_config,
                                                                       Profiler *a_profiler,
                                                                       const frameGraphBuildProgress &a_progress)
{
    return create_internal(a_resources, a_swapChain, std::move(a_config), a_profiler, {}, {}, a_progress);
}

/// @brief 再生成時に CPU 系列を再登録せず、既存の履歴と記録先を引き継ぐ
Result<std::unique_ptr<DX12MainFrameGraph>> DX12MainFrameGraph::create_internal(
    const DX12ResourceContext &a_resources, DX12SwapChain &a_swapChain, DX12MainFrameGraphConfig a_config,
    Profiler *a_profiler, ProfileMetric a_recordTimings, ProfileMetric a_frameWaitTimings,
    const frameGraphBuildProgress &a_progress)
{
    using GraphResult = Result<std::unique_ptr<DX12MainFrameGraph>>;
    // Backend の生成基盤を借用し、描画に必要な Device、Queue と枠数を検証する
    auto &device = a_resources.get_render_device();
    // 0 番の Back Buffer は形状と Format の取得に使い、実際の描画先は Frame ごとに選ぶ
    // SwapChain の実寸法と形式を FinalColor の生成条件に使う
    auto *backBuffer = a_swapChain.back_buffer(0);
    if (!device.device() || !backBuffer || !a_swapChain.graphics_queue() || a_config.frameCount == 0)
    {
        return GraphResult::failure({ErrorCategory::InvalidArgument, "DX12MainFrameGraph.create"});
    }
    // 表示用 Pipeline と Resource 生成が対応する二次元 Color Texture に限定する
    const auto nativeDesc = backBuffer->GetDesc();
    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || nativeDesc.Width == 0 ||
        nativeDesc.Width > (std::numeric_limits<std::uint32_t>::max)() || nativeDesc.Height == 0 ||
        nativeDesc.Height > (std::numeric_limits<std::uint32_t>::max)() || nativeDesc.MipLevels != 1 ||
        nativeDesc.DepthOrArraySize != 1 || nativeDesc.SampleDesc.Count != 1 ||
        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0 ||
        (nativeDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && nativeDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM))
    {
        return GraphResult::failure({ErrorCategory::InvalidArgument, "DX12MainFrameGraph.create.back_buffer"});
    }
    // FinalColorTexture の生成仕様を表示先に合わせる。GPU Texture の実体化は後段で行う
    GpuTexture2DDesc colorDesc{static_cast<std::uint32_t>(nativeDesc.Width),
                               static_cast<std::uint32_t>(nativeDesc.Height)};
    colorDesc.format =
        nativeDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ? GpuTextureFormat::Rgba8Unorm : GpuTextureFormat::Bgra8Unorm;
    colorDesc.isRenderTarget = true;
    colorDesc.clearColor = a_config.clearColor;
    // 抽象層で FinalColor と外部 BackBuffer を宣言し、Clear、追加 Pass、表示 Pass の Plan を構築する
    // 表示 Pass は Back Buffer への描画を担い、SwapChain の Present は Graph 提出後に Host が行う
    auto &pipelines = a_resources.get_pipeline_manager();
    if (pipelines.device() != device.device())
    {
        return GraphResult::failure({ErrorCategory::InvalidArgument, "DX12MainFrameGraph.create.pipeline_device"});
    }
    try
    {
        auto result = std::make_unique<DX12MainFrameGraph>(CreateToken{});
        if (!a_profiler)
        {
            result->m_ownedProfiler = std::make_unique<Profiler>();
            a_profiler = result->m_ownedProfiler.get();
        }
        result->m_profiler = a_profiler;
        result->m_clock = &a_resources.get_clock();
        // Resize は同じ系列の Handle を共有し、初回生成時だけ Registry へ登録する
        result->m_recordTimings =
            a_recordTimings.is_valid() ? std::move(a_recordTimings) : a_profiler->create_metric("Graph.Record");
        result->m_frameWaitTimings = a_frameWaitTimings.is_valid() ? std::move(a_frameWaitTimings)
                                                                   : a_profiler->create_metric("Graph.FrameFenceWait");
        // Graph が消費する設定とは別に、Resize で再実行する Callback と Factory を保持する
        const bool hasOneShotDisplayPass = a_config.displayPass != nullptr;
        const auto build = [&]()
        {
            MainFrameGraphConfig compositionConfig;
            compositionConfig.configure = a_config.configure;
            compositionConfig.display = a_swapChain.output_config().display;
            compositionConfig.displayPass = std::move(a_config.displayPass);
            compositionConfig.displayPassFactory = a_config.displayPassFactory;
            compositionConfig.isFinalColorClearEnabled = a_config.isFinalColorClearEnabled;
            return create_main_frame_graph(colorDesc, {pipelines}, std::move(compositionConfig), a_progress);
        };
        auto compositionResult = build();
        // 失敗した Graph とその Pipeline が破棄された後で、停止した機能を除いて Pass を再登録する
        // Modern・Mesh Shader・Inline RayQuery が各一度ずつ失敗しても復旧できる回数に制限する
        constexpr unsigned k_maxRetries = 3;
        for (unsigned attempt = 0; !compositionResult.has_value() && attempt < k_maxRetries; ++attempt)
        {
            const auto &error = *compositionResult.try_error();
            if (hasOneShotDisplayPass || !a_config.recoverBuild || !can_retry_graph_setup(error) ||
                FAILED(device.device()->GetDeviceRemovedReason()))
            {
                break;
            }
            try
            {
                if (!a_config.recoverBuild(error))
                {
                    break;
                }
            }
            catch (const std::bad_alloc &)
            {
                throw;
            }
            catch (...)
            {
                return GraphResult::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.recoverBuild"});
            }
            report_log_error("DX12MainFrameGraph.fallback", error, LogLevel::Warning);
            compositionResult = build();
        }
        if (!compositionResult.has_value())
        {
            return GraphResult::failure(*compositionResult.try_error());
        }
        auto composition = compositionResult.take_value();
        // Plan に従って枠ごとの一時 Resource と RTV／SRV を生成する
        // BackBuffer の RTV は SwapChain から借用するため、Graph 側で重複生成しない
        auto framesResult = DX12FrameGraphFrames::create(a_resources, *composition.graph->plan(),
            {a_config.frameCount, composition.backBuffer, a_config.collectPipelineStatistics, a_config.reuseBudgetBytes},
            a_profiler);
        if (!framesResult.has_value())
        {
            return GraphResult::failure(*framesResult.try_error());
        }
        // 配列確保を先に完了させ、確保失敗時に不完全な管理状態へ Resource の所有権を移さない
        result->m_poolLeases.resize(a_config.frameCount);
        result->m_externalBindings.resize(a_config.frameCount);
        result->m_isPrepared.resize(a_config.frameCount, false);
        result->m_diagnostics.resize(a_config.frameCount);
        // Graph は Build で生成した Pipeline の解放責任を持ち、Manager と SwapChain は非所有で参照する
        result->m_graph = std::move(composition.graph);
        result->m_backBuffer = composition.backBuffer;
        result->m_frames = framesResult.take_value();
        result->m_pipelineManager = &pipelines;
        result->m_swapChain = &a_swapChain;
        result->m_configure = std::move(a_config.configure);
        result->m_displayPassFactory = std::move(a_config.displayPassFactory);
        result->m_recoverBuild = std::move(a_config.recoverBuild);
        result->m_clearColor = a_config.clearColor;
        result->m_frameCount = a_config.frameCount;
        result->m_hasOneShotDisplayPass = hasOneShotDisplayPass;
        result->m_isFinalColorClearEnabled = a_config.isFinalColorClearEnabled;
        result->m_collectPipelineStatistics = a_config.collectPipelineStatistics;
        result->m_reuseBudgetBytes = a_config.reuseBudgetBytes;
        // Frame ごとの Callback 配列を先に確保し、記録時の生成を避ける
        auto cacheResult = result->build_execution_cache();
        if (!cacheResult.has_value())
        {
            return GraphResult::failure(*cacheResult.try_error());
        }
        return GraphResult::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        // この生成段階のメモリ確保失敗を Result に変換し、途中生成物は所有者の破棄で回収する
        return GraphResult::failure({ErrorCategory::PlatformFailure, "DX12MainFrameGraph.create.allocation"});
    }
}

/// @brief 明示停止されなかった枠も GPU 完了を待って破棄する
DX12MainFrameGraph::~DX12MainFrameGraph()
{
    auto result = shutdown();
    if (!result.has_value())
    {
        report_log_error("DX12MainFrameGraph.shutdown", *result.try_error(), LogLevel::Fatal);
        std::terminate();
    }
}

/// @brief Barrier 計画と各 Pass の execute を同じ Graphics List に記録する
Result<void> DX12MainFrameGraph::record(std::uint32_t a_frameIndex, DX12GpuCommandContext &a_context)
{
    if (!m_graph || !m_graph->plan() || a_context.type() != QueueType::Graphics ||
        a_context.state() != CommandState::Recording)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.record"});
    }
    auto enabledResult = m_graph->validate_enabled();
    if (!enabledResult.has_value())
    {
        return enabledResult;
    }
    auto prepareResult = prepare_frame(a_frameIndex);
    if (!prepareResult.has_value())
    {
        return prepareResult;
    }
    auto recordResult = record_range(a_frameIndex, a_context, 0, m_graph->plan()->passes().size(), true);
    if (!recordResult.has_value())
    {
        discard_unsubmitted(a_frameIndex);
    }
    return recordResult;
}

/// @brief 物理枠と共有 Pool 資源の競合を待機せず確認する
Result<bool> DX12MainFrameGraph::is_frame_ready(std::uint32_t a_frameIndex) const
{
    if (!m_frames || !m_graph || !m_graph->plan())
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.is_frame_ready"});
    }
    auto ready = m_frames->is_frame_ready(a_frameIndex);
    if (!ready.has_value() || !*ready.try_value())
    {
        return ready;
    }
    // 外部 ResourcePool から借りる資源の競合も非待機で確認する
    for (const auto index : m_poolResourceIndices)
    {
        const auto &resource = m_graph->plan()->resources()[index];
        auto available = resource.pool->can_acquire(
            resource.poolHandle, resource.isWritten || resource.needsExclusiveStateAccess ? GpuResourceAccess::Write
                                                                                          : GpuResourceAccess::Read);
        if (!available.has_value() || !*available.try_value())
        {
            return available;
        }
    }
    return Result<bool>::success(true);
}

/// @brief 複数 Queue へ分ける前に枠の物理 Resource を一度だけ借用する
Result<void> DX12MainFrameGraph::prepare_frame(std::uint32_t a_frameIndex)
{
    TimingTraceScope traceScope("Graph.Prepare");
    if (!m_graph || !m_graph->plan() || !m_frames || !m_swapChain || a_frameIndex >= m_frames->frame_count() ||
        m_isPrepared[a_frameIndex] || !m_poolLeases[a_frameIndex].empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.prepare_frame"});
    }
    // 今回の Present 対象 Back Buffer を Graph の外部 Binding に接続する
    auto *backBuffer = m_swapChain->back_buffer(m_swapChain->current_index());
    if (!backBuffer || !m_frames->graph_resources(a_frameIndex))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.prepare_frame.resources"});
    }
    const auto waitStart = m_clock->now();
    TimingTraceScope traceReuse("Graph.FrameReuse");
    // 同じ GPU 枠の以前の提出を完了させて再利用する
    auto beginResult = m_frames->begin_frame(a_frameIndex);
    traceReuse.finish();
    {
        std::lock_guard lock(m_performanceMutex);
        m_frameWaitTimings.add(m_clock->now() - waitStart);
        if (beginResult.has_value() && m_frames->has_gpu_sample(a_frameIndex))
        {
            try
            {
                // 再利用前に回収できた GPU Timestamp を Profiler の系列へ反映する
                const auto timings = m_frames->gpu_timings(a_frameIndex);
                m_gpuPasses.assign(timings.begin(), timings.end());
                ++m_completedGpuFrames;
            }
            catch (const std::bad_alloc &)
            {
                return Result<void>::failure(
                    {ErrorCategory::PlatformFailure, "DX12MainFrameGraph.performance.allocation"});
            }
        }
    }
    if (!beginResult.has_value())
    {
        return beginResult;
    }
    // 同じ枠の完了を確認した後でだけ GPU の診断と任意のサムネイルを回収する
    m_diagnostics[a_frameIndex].collect(*m_graph->plan());
    m_initialRecorded[a_frameIndex] = false;
    m_frameRecordDurations[a_frameIndex] = {};
    try
    {
        auto &external = m_externalBindings[a_frameIndex];
        auto &leases = m_poolLeases[a_frameIndex];
        external.clear();
        leases.clear();
        const auto fail = [this, a_frameIndex](Error a_error)
        {
            clear_frame(a_frameIndex);
            return Result<void>::failure(std::move(a_error));
        };
        external.push_back({m_backBuffer, backBuffer});
        for (const auto index : m_poolResourceIndices)
        {
            const auto &plannedResource = m_graph->plan()->resources()[index];
            const bool needsExclusive = plannedResource.isWritten || plannedResource.needsExclusiveStateAccess;
            // Plan が要求する Access に合わせて外部資源の Lease を保持する
            auto leaseResult = plannedResource.pool->acquire_wait(
                plannedResource.poolHandle, needsExclusive ? GpuResourceAccess::Write : GpuResourceAccess::Read);
            if (!leaseResult.has_value())
            {
                return fail(*leaseResult.try_error());
            }
            auto lease = leaseResult.take_value();
            auto *resource = dynamic_cast<DX12GpuResource *>(lease->resource());
            if (!resource || !resource->resource())
            {
                return fail({ErrorCategory::InvalidState, "DX12MainFrameGraph.prepare_frame.pool_resource"});
            }
            external.push_back({plannedResource.handle, resource->resource()});
            leases.push_back(std::move(lease));
        }
        // SwapChain が所有する RTV を借用し、Graph 側で重複生成しない
        auto backRtvResult = m_swapChain->rtv(m_swapChain->current_index());
        if (!backRtvResult.has_value())
        {
            return fail(*backRtvResult.try_error());
        }
        // 一時 Texture と外部 Binding の RTV / SRV を今回の枠へ揃える
        auto viewsResult =
            m_frames->prepare_imported_views(a_frameIndex, *m_graph->plan(), external, *backRtvResult.try_value());
        if (!viewsResult.has_value())
        {
            return fail(*viewsResult.try_error());
        }
        m_isPrepared[a_frameIndex] = true;
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        clear_frame(a_frameIndex);
        return Result<void>::failure({ErrorCategory::PlatformFailure, "DX12MainFrameGraph.prepare_frame.allocation"});
    }
}

/// @brief 準備済み Binding を使い、各 Queue に割り当てた範囲だけを記録する
Result<void> DX12MainFrameGraph::record_range(std::uint32_t a_frameIndex, DX12GpuCommandContext &a_context,
                                              std::size_t a_firstPass, std::size_t a_passCount, bool a_includeFinal)
{
    TimingTraceScope traceRecord("Graph.Record");
    if (!m_graph || !m_graph->plan() || !m_frames || a_frameIndex >= m_isPrepared.size() ||
        !m_isPrepared[a_frameIndex] || a_context.state() != CommandState::Recording ||
        a_firstPass > m_graph->plan()->passes().size() || a_passCount > m_graph->plan()->passes().size() - a_firstPass)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.record_range"});
    }
    auto *resources = m_frames->graph_resources(a_frameIndex);
    if (!resources)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.record_range.resources"});
    }
    const auto start = m_clock->now();
    auto &prepared = m_prepared[a_frameIndex];
    if (prepared.planId == 0)
    {
        // Native Resource と必要な状態遷移を、記録開始前に解決する
        auto preparation = DX12FrameGraphExecutor::prepare(*m_graph->plan(), *resources,
                                                           m_externalBindings[a_frameIndex], a_context, prepared);
        if (!preparation.has_value())
        {
            return preparation;
        }
    }
    m_recordingContexts[a_frameIndex] = &a_context;
    const auto callbacks = std::span<const dx12FrameGraphPassCallback>(m_callbacks[a_frameIndex]);
    // 確保済み Callback を使い、指定範囲の Pass と Barrier を記録する
    auto result = DX12FrameGraphExecutor::record_prepared(
        *m_graph->plan(), *resources, prepared, callbacks.subspan(a_firstPass, a_passCount), a_context, a_firstPass,
        a_passCount, a_includeFinal,
        !m_initialRecorded[a_frameIndex] && a_firstPass == 0 && a_context.type() == QueueType::Graphics);
    m_recordingContexts[a_frameIndex] = nullptr;
#if defined(CUE_ENABLE_TRACYX)
    if (result.has_value() && a_includeFinal && tracy_is_connected() && a_context.type() == QueueType::Graphics)
    {
        // 表示前に BackBuffer は PRESENT へ戻っている。取得後も同じ状態に戻す
        auto *backBuffer = m_swapChain->back_buffer(m_swapChain->current_index());
        m_diagnostics[a_frameIndex].capture(*m_pipelineManager->device(), *a_context.command_list(), *backBuffer);
    }
#endif
    if (result.has_value() && a_firstPass == 0 && a_context.type() == QueueType::Graphics)
    {
        m_initialRecorded[a_frameIndex] = true;
    }
    m_frameRecordDurations[a_frameIndex] += m_clock->now() - start;
    return result;
}

/// @brief Build 済み Pass 対応と Callback を一度だけ構築する
Result<void> DX12MainFrameGraph::build_execution_cache()
{
    try
    {
        m_poolResourceIndices.clear();
        // 外部 Pool に属する Resource の Index を事前に絞る
        for (const auto &resource : m_graph->plan()->resources())
            if (resource.pool)
            {
                m_poolResourceIndices.push_back(resource.handle.index);
            }
        const auto &passes = m_graph->plan()->passes();
        m_prepared.resize(m_frameCount);
        m_callbacks.resize(m_frameCount);
        m_recordingContexts.resize(m_frameCount, nullptr);
        m_initialRecorded.resize(m_frameCount, false);
        m_frameRecordDurations.resize(m_frameCount);
        m_queueByPass.resize(m_frameCount);
        m_fenceByPass.resize(m_frameCount);
        // GPU 枠ごとの作業配列を実行前に確保する
        for (std::uint32_t frame = 0; frame < m_frameCount; ++frame)
        {
            m_externalBindings[frame].reserve(m_poolResourceIndices.size() + 1);
            m_poolLeases[frame].reserve(m_poolResourceIndices.size());
            // 除外後の実行順と元の Pass Handle は連番で対応しない場合がある
            m_queueByPass[frame].resize(m_graph->plan()->declared_pass_count(), nullptr);
            m_fenceByPass[frame].resize(m_graph->plan()->declared_pass_count(), 0);
            auto &callbacks = m_callbacks[frame];
            callbacks.clear();
            callbacks.reserve(passes.size());
            // Plan の Pass と抽象 Pass の実体を一度だけ対応付ける
            for (std::size_t index = 0; index < passes.size(); ++index)
            {
                auto *pass = m_graph->pass(passes[index].handle);
                if (!pass)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.cache.pass"});
                }
                callbacks.emplace_back(
                    [this, pass, frame, index](ID3D12GraphicsCommandList &a_list,
                                               const DX12FrameGraphPassContext &a_resources) -> Result<void>
                    {
                        // Callback が後続 Pass の状態を変えても、その Pass の記録前に拒否する
                        if (!pass->is_enabled())
                            return Result<void>::failure(
                                {ErrorCategory::InvalidState, "DX12MainFrameGraph.record.disabled_pass"});
                        DX12FrameGraphContext context({.width = m_graph->width(),
                                                       .height = m_graph->height(),
                                                       .frameIndex = frame,
                                                       .command = *m_recordingContexts[frame],
                                                       .resources = a_resources,
                                                       .plan = *m_graph->plan(),
                                                       .pass = m_graph->plan()->passes()[index],
                                                       .frames = *m_frames,
                                                       .pipelines = *m_pipelineManager,
                                                       .diagnostics = &m_diagnostics[frame],
                                                       .passIndex = static_cast<std::uint32_t>(index)});
                        m_frames->begin_pass(frame, index, a_list);
                        // Pass 本体の前後を GPU Timestamp の計測区間にする
                        auto result = m_graph->execute_pass(index, context);
                        m_frames->end_pass(frame, index, a_list);
                        m_diagnostics[frame].finish_pass(a_list);
                        return result;
                    });
            }
        }
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "DX12MainFrameGraph.cache.allocation"});
    }
}

/// @brief Render の集計を Lock 内で複写し、借用可変データを公開しない
MainFrameGraphPerformance DX12MainFrameGraph::performance() const
{
    std::lock_guard lock(m_performanceMutex);
    return {m_recordTimings.statistics(), m_frameWaitTimings.statistics(), {}, m_gpuPasses, m_completedGpuFrames};
}

/// @brief GPU が終わった枠の Pool Lease と Native Binding を返す
void DX12MainFrameGraph::clear_frame(std::uint32_t a_frameIndex) noexcept
{
    m_poolLeases[a_frameIndex].clear();
    m_externalBindings[a_frameIndex].clear();
    m_isPrepared[a_frameIndex] = false;
    m_prepared[a_frameIndex].planId = 0;
}

/// @brief Pool が返した基底 Context を DX12 記録器へ渡す
Result<void> DX12MainFrameGraph::record(std::uint32_t a_frameIndex, ICommandContext &a_context)
{
    auto *context = dynamic_cast<DX12GpuCommandContext *>(&a_context);
    if (!context)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12MainFrameGraph.record.context"});
    }
    return record(a_frameIndex, *context);
}

/// @brief Graph が Pool の Command と SwapChain の Graphics Queue を使って提出する
Result<bool> DX12MainFrameGraph::execute_graphics(std::uint32_t a_frameIndex, ICommandPool &a_commandPool,
                                                  std::function<bool()> a_shouldCancel)
{
    if (!m_graph || !m_swapChain || !m_swapChain->graphics_queue())
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.execute"});
    }
    auto frequency = m_swapChain->graphics_queue()->get_timestamp_frequency();
    if (!frequency.has_value())
    {
        return Result<bool>::failure(*frequency.try_error());
    }
    m_frames->set_timestamp_frequency(a_frameIndex, QueueType::Graphics, *frequency.try_value(),
                                      m_swapChain->graphics_queue()->identity());
    auto result =
        m_graph->execute(a_frameIndex, a_commandPool, *m_swapChain->graphics_queue(), *this, std::move(a_shouldCancel));
    if (!result.has_value())
    {
        return Result<bool>::failure(*result.try_error());
    }
    return Result<bool>::success(static_cast<bool>(*result.try_value()));
}

/// @brief 異なる Queue の Pass を依存順に提出し、最終 Graphics 完了点へ集約する
Result<bool> DX12MainFrameGraph::execute(std::uint32_t a_frameIndex, const DX12ExecutionContext &a_execution,
                                         std::function<bool()> a_shouldCancel)
{
    TimingTraceScope traceScope("Graph.Execute");
    // Skip / 失敗時に前回の提出を今回の Frame として扱わせない
    m_latestCompletion.reset();
    auto &commandPool = a_execution.get_command_pool();
    auto &queuePool = a_execution.get_queue_pool();
    if (!m_graph || !m_graph->plan() || !m_swapChain || !m_swapChain->graphics_queue() ||
        a_frameIndex >= m_poolLeases.size())
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.execute_queues"});
    }
    auto enabledResult = m_graph->validate_enabled();
    if (!enabledResult.has_value())
    {
        return Result<bool>::failure(*enabledResult.try_error());
    }
    const auto &passes = m_graph->plan()->passes();
    if (std::all_of(passes.begin(), passes.end(),
                    [](const auto &a_pass) { return a_pass.queue == QueueType::Graphics; }))
    {
        return execute_graphics(a_frameIndex, commandPool, std::move(a_shouldCancel));
    }
    if (a_shouldCancel && a_shouldCancel())
    {
        return Result<bool>::success(false);
    }
    std::shared_ptr<SharedCommandCompletion> completion;
    std::vector<commandCompletion> submissions;
    auto &queueByPass = m_queueByPass[a_frameIndex];
    auto &fenceByPass = m_fenceByPass[a_frameIndex];
    std::fill(queueByPass.begin(), queueByPass.end(), nullptr);
    std::fill(fenceByPass.begin(), fenceByPass.end(), 0);
    try
    {
        completion = std::make_shared<SharedCommandCompletion>();
        submissions.reserve(passes.size() + 1);
    }
    catch (const std::bad_alloc &)
    {
        return Result<bool>::failure({ErrorCategory::PlatformFailure, "DX12MainFrameGraph.execute_queues.allocation"});
    }
    // 提出前に外部 Lease と描画先の Binding を確定する
    auto prepareResult = prepare_frame(a_frameIndex);
    if (!prepareResult.has_value())
    {
        return Result<bool>::failure(*prepareResult.try_error());
    }
    auto fail = [this, a_frameIndex, &submissions](Error a_error) -> Result<bool>
    {
        // 途中まで提出した失敗でも、GPU 完了前に Lease を解放しない
        for (auto &submission : submissions)
        {
            auto waitResult = submission->wait();
            if (!waitResult.has_value())
            {
                return Result<bool>::failure(*waitResult.try_error());
            }
        }
        clear_frame(a_frameIndex);
        return Result<bool>::failure(std::move(a_error));
    };
    queueLease computeQueue;
    queueLease copyQueue;
    std::uint64_t latestComputeFence = 0;
    std::uint64_t latestCopyFence = 0;
    auto *graphicsQueue = m_swapChain->graphics_queue();
    auto graphicsFrequency = graphicsQueue->get_timestamp_frequency();
    if (!graphicsFrequency.has_value())
    {
        return fail(*graphicsFrequency.try_error());
    }
    m_frames->set_timestamp_frequency(a_frameIndex, QueueType::Graphics, *graphicsFrequency.try_value(),
                                      graphicsQueue->identity());
    std::uint64_t initialFence = 0;
    if (!m_graph->plan()->initial_barriers().empty())
    {
        // 複数 Queue の Pass より先に必要な初期 Barrier を Graphics へ提出する
        auto initialCommandResult = commandPool.acquire(QueueType::Graphics);
        if (!initialCommandResult.has_value())
        {
            return fail(*initialCommandResult.try_error());
        }
        auto initialCommand = initialCommandResult.take_value();
        auto *initialContext = dynamic_cast<DX12GpuCommandContext *>(initialCommand.get());
        if (!initialContext)
        {
            return fail({ErrorCategory::InvalidState, "DX12MainFrameGraph.initial_context"});
        }
        auto recorded = record_range(a_frameIndex, *initialContext, 0, 0, false);
        if (!recorded.has_value())
        {
            return fail(*recorded.try_error());
        }
        auto closed = initialCommand->close();
        if (!closed.has_value())
        {
            return fail(*closed.try_error());
        }
        auto submitted = commandPool.submit(*graphicsQueue, *initialCommand);
        if (!submitted.has_value())
        {
            return Result<bool>::failure(*submitted.try_error());
        }
        auto token = submitted.take_value();
        initialFence = token->fence_value();
        const auto initialIdentity = token->queue_identity();
        submissions.push_back(std::move(token));
        if (initialFence == 0 || initialIdentity != graphicsQueue->identity())
        {
            return fail({ErrorCategory::InvalidState, "DX12MainFrameGraph.initial_fence"});
        }
    }
    // 同じ Queue 種類で連続する Pass を一つの提出範囲へまとめる
    for (std::size_t index = 0; index < passes.size();)
    {
        const auto type = passes[index].queue;
        IQueueContext *queue = graphicsQueue;
        if (type == QueueType::Compute)
        {
            if (!computeQueue)
            {
                auto queueResult = queuePool.acquire(type);
                if (!queueResult.has_value())
                {
                    return fail(*queueResult.try_error());
                }
                computeQueue = queueResult.take_value();
            }
            queue = computeQueue.get();
        }
        else if (type == QueueType::Copy)
        {
            if (!copyQueue)
            {
                auto queueResult = queuePool.acquire(type);
                if (!queueResult.has_value())
                {
                    return fail(*queueResult.try_error());
                }
                copyQueue = queueResult.take_value();
            }
            queue = copyQueue.get();
        }
        std::size_t end = index + 1;
        while (end < passes.size() && passes[end].queue == type && !passes[end].startsSubmission)
        {
            ++end;
        }
        if (m_frames->timestamp_supported(type))
        {
            auto frequency = queue->get_timestamp_frequency();
            if (!frequency.has_value())
            {
                return fail(*frequency.try_error());
            }
            m_frames->set_timestamp_frequency(a_frameIndex, type, *frequency.try_value(), queue->identity());
        }
        if (initialFence != 0 && queue != graphicsQueue)
        {
            // 初期 Barrier を持つ Graphics 提出の完了を Queue 側で待つ
            auto waitResult = queue->wait_for_queue(*graphicsQueue, initialFence);
            if (!waitResult.has_value())
            {
                return fail(*waitResult.try_error());
            }
        }
        // 別 Queue の依存 Pass が発行した Fence を範囲ごとに確認する
        for (std::size_t passIndex = index; passIndex < end; ++passIndex)
            for (const auto dependency : passes[passIndex].dependencies)
            {
                const bool isInBatch =
                    std::any_of(passes.begin() + index, passes.begin() + passIndex,
                                [dependency](const auto &a_pass) { return a_pass.handle.index == dependency.index; });
                if (isInBatch)
                {
                    continue;
                }
                if (dependency.index >= queueByPass.size() || !queueByPass[dependency.index] ||
                    fenceByPass[dependency.index] == 0)
                {
                    return fail({ErrorCategory::InvalidState, "DX12MainFrameGraph.execute_queues.dependency"});
                }
                auto *producerQueue = queueByPass[dependency.index];
                if (producerQueue != queue)
                {
                    // 依存元の実提出 Fence を待ち、資源の使用順を保つ
                    auto waitResult = queue->wait_for_queue(*producerQueue, fenceByPass[dependency.index]);
                    if (!waitResult.has_value())
                    {
                        return fail(*waitResult.try_error());
                    }
#if defined(CUE_ENABLE_TRACYX)
                    // 同一 Queue の順序依存と、実際に別 Queue へ発行した待機を区別する
                    if (tracy_is_connected() && timing_trace_frame() != k_unknownTimingFrame)
                    {
                        char marker[144]{};
                        const auto length = std::snprintf(marker, sizeof(marker), "CueFG1 %llu W %llu %zu %u %llu",
                            m_graph->plan()->id(), timing_trace_frame() + 1, passIndex, dependency.index,
                            fenceByPass[dependency.index]);
                        if (length > 0 && static_cast<std::size_t>(length) < sizeof(marker))
                        {
                            trace_tracy_graph({marker, static_cast<std::size_t>(length)});
                        }
                    }
#endif
                }
            }
        // この範囲の Queue 種類に対応する Command を借りる
        auto commandResult = commandPool.acquire(type);
        if (!commandResult.has_value())
        {
            return fail(*commandResult.try_error());
        }
        auto command = commandResult.take_value();
        auto *context = dynamic_cast<DX12GpuCommandContext *>(command.get());
        if (!context)
        {
            return fail({ErrorCategory::InvalidState, "DX12MainFrameGraph.execute_queues.context"});
        }
        // 範囲内の Pass だけを記録し、最終 Barrier は後段へ残す
        auto recordResult = record_range(a_frameIndex, *context, index, end - index, false);
        if (!recordResult.has_value())
        {
            return fail(*recordResult.try_error());
        }
        auto closeResult = command->close();
        if (!closeResult.has_value())
        {
            return fail(*closeResult.try_error());
        }
        // 記録と Close が成功した Command だけを Queue へ提出する
        auto submitResult = commandPool.submit(*queue, *command);
        if (!submitResult.has_value())
        {
            // 提出結果が不明な場合は Lease を保持し、GPU Resource の早期破棄を防ぐ
            return Result<bool>::failure(*submitResult.try_error());
        }
        auto token = submitResult.take_value();
        const auto fence = token->fence_value();
        if (fence == 0 || token->queue_identity() != queue->identity())
        {
            submissions.push_back(std::move(token));
            return fail({ErrorCategory::InvalidState, "DX12MainFrameGraph.submit_fence"});
        }
        submissions.push_back(std::move(token));
        // 各 Pass が属した Queue と Fence を後続依存のために保持する
        for (std::size_t passIndex = index; passIndex < end; ++passIndex)
        {
            queueByPass[passes[passIndex].handle.index] = queue;
            fenceByPass[passes[passIndex].handle.index] = fence;
        }
        if (type == QueueType::Compute)
        {
            latestComputeFence = fence;
        }
        else if (type == QueueType::Copy)
        {
            latestCopyFence = fence;
        }
        index = end;
    }
    if (latestComputeFence != 0)
    {
        // Compute の最後の提出を Graphics の終了処理へ合流させる
        auto waitResult = graphicsQueue->wait_for_queue(*computeQueue, latestComputeFence);
        if (!waitResult.has_value())
        {
            return fail(*waitResult.try_error());
        }
    }
    if (latestCopyFence != 0)
    {
        // Copy の最後の提出も同じ終了処理へ合流させる
        auto waitResult = graphicsQueue->wait_for_queue(*copyQueue, latestCopyFence);
        if (!waitResult.has_value())
        {
            return fail(*waitResult.try_error());
        }
    }
    auto finalCommandResult = commandPool.acquire(QueueType::Graphics);
    if (!finalCommandResult.has_value())
    {
        return fail(*finalCommandResult.try_error());
    }
    auto finalCommand = finalCommandResult.take_value();
    auto *finalContext = dynamic_cast<DX12GpuCommandContext *>(finalCommand.get());
    if (!finalContext)
    {
        return fail({ErrorCategory::InvalidState, "DX12MainFrameGraph.execute_queues.final_context"});
    }
    // 合流後に外部資源の最終状態と Present 状態への遷移を記録する
    auto finalRecordResult = record_range(a_frameIndex, *finalContext, passes.size(), 0, true);
    if (!finalRecordResult.has_value())
    {
        return fail(*finalRecordResult.try_error());
    }
    auto finalCloseResult = finalCommand->close();
    if (!finalCloseResult.has_value())
    {
        return fail(*finalCloseResult.try_error());
    }
    auto finalSubmitResult = commandPool.submit(*graphicsQueue, *finalCommand);
    if (!finalSubmitResult.has_value())
    {
        return Result<bool>::failure(*finalSubmitResult.try_error());
    }
    completion->set(finalSubmitResult.take_value());
    // 全提出を覆う Completion を Frame と Resource Lease に登録する
    auto markResult = mark_submitted(a_frameIndex, completion);
    if (!markResult.has_value())
    {
        return Result<bool>::failure(*markResult.try_error());
    }
    m_graph->notify_frame_submitted(a_frameIndex);
    return Result<bool>::success(true);
}

/// @brief 枠の再利用と停止の待機に使う完了点を登録する
Result<void> DX12MainFrameGraph::mark_submitted(std::uint32_t a_frameIndex,
                                                std::shared_ptr<ICommandCompletion> a_completion)
{
    TimingTraceScope traceSubmitted("Graph.MarkSubmitted");
    if (!m_frames || a_frameIndex >= m_poolLeases.size() || !a_completion)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.mark_submitted"});
    }
    // 一時資源の枠を、今回の GPU 完了点まで再利用禁止にする
    auto frameResult = m_frames->mark_submitted(a_frameIndex, a_completion);
    if (!frameResult.has_value())
    {
        auto waitResult = a_completion->wait();
        if (!waitResult.has_value())
        {
            return waitResult;
        }
        clear_frame(a_frameIndex);
        return frameResult;
    }
    m_diagnostics[a_frameIndex].submitted();
#if defined(CUE_ENABLE_TRACYX)
    trace_frame_activity(timing_trace_frame());
#endif
    for (auto &lease : m_poolLeases[a_frameIndex])
    {
        // 外部資源の最終利用も同じ GPU 完了点に結び付ける
        auto markResult = lease->mark_submitted(a_completion);
        if (!markResult.has_value())
        {
            auto waitResult = a_completion->wait();
            if (!waitResult.has_value())
            {
                return waitResult;
            }
            clear_frame(a_frameIndex);
            return markResult;
        }
    }
    clear_frame(a_frameIndex);
    {
        std::lock_guard lock(m_performanceMutex);
        m_recordTimings.add(m_frameRecordDurations[a_frameIndex]);
    }
    m_latestCompletion = std::move(a_completion);
    return Result<void>::success();
}

/// @brief Command List の未提出が確定した枠を再記録可能にする
void DX12MainFrameGraph::discard_unsubmitted(std::uint32_t a_frameIndex) noexcept
{
    if (a_frameIndex < m_poolLeases.size())
    {
        clear_frame(a_frameIndex);
    }
}

/// @brief 検証済み Plan を返す
const FrameGraphPlan &DX12MainFrameGraph::plan() const noexcept
{
    return *m_graph->plan();
}

/// @brief 旧 Graph の GPU 利用を終えてから BackBuffer を変更し、新しい Plan と物理枠を作る
Result<void> DX12MainFrameGraph::resize(const DX12ResourceContext &a_resources, std::uint32_t a_width,
                                        std::uint32_t a_height)
{
    if (a_width == 0 || a_height == 0 || !m_swapChain || m_frameCount == 0 ||
        (m_pipelineManager && m_pipelineManager != &a_resources.get_pipeline_manager()) ||
        (m_clock && m_clock != &a_resources.get_clock()))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12MainFrameGraph.resize"});
    }
    if (m_graph && m_frames && m_swapChain->output_config().width == a_width &&
        m_swapChain->output_config().height == a_height)
    {
        return Result<void>::success();
    }
    // 一回限りの表示 Pass は旧 Graph が所有する。Factory がなければ破棄前に拒否する
    if (m_hasOneShotDisplayPass && !m_displayPassFactory)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.resize.display_factory"});
    }
    for (std::size_t index = 0; index < m_poolLeases.size(); ++index)
    {
        if (m_isPrepared[index] || !m_poolLeases[index].empty())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12MainFrameGraph.resize.pending_submission"});
        }
    }

    DX12MainFrameGraphConfig rebuildConfig;
    rebuildConfig.frameCount = m_frameCount;
    rebuildConfig.clearColor = m_clearColor;
    rebuildConfig.isFinalColorClearEnabled = m_isFinalColorClearEnabled;
    rebuildConfig.collectPipelineStatistics = m_collectPipelineStatistics;
    rebuildConfig.reuseBudgetBytes = m_reuseBudgetBytes;
    try
    {
        // Callback の複製失敗は旧 Graph と BackBuffer に手を触れる前に返す
        rebuildConfig.configure = m_configure;
        rebuildConfig.displayPassFactory = m_displayPassFactory;
        rebuildConfig.recoverBuild = m_recoverBuild;
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "DX12MainFrameGraph.resize.config_allocation"});
    }

    auto *swapChain = m_swapChain;
    if (m_frames)
    {
        auto stopped = shutdown();
        if (!stopped.has_value())
        {
            return stopped;
        }
        // 再構築が失敗しても同じ SwapChain に対する再試行入口を維持する
        m_swapChain = swapChain;
    }
    // SwapChain 自身が同一サイズの完成状態を省略し、途中取得失敗の部分状態は再試行する
    // 旧 Graph の GPU 利用終了後に Back Buffer を再取得する
    auto resized = swapChain->resize(a_width, a_height);
    if (!resized.has_value())
    {
        return resized;
    }
    // 再構築後も Host の同じ記録先を使い、Graph の CPU 統計は既存の Metric に保持する
    auto rebuiltResult = create_internal(a_resources, *swapChain, std::move(rebuildConfig), m_profiler, m_recordTimings,
                                         m_frameWaitTimings);
    if (!rebuiltResult.has_value())
    {
        return Result<void>::failure(*rebuiltResult.try_error());
    }
    // 新しい Graph の所有資源を既存の実行オブジェクトへ移す
    auto rebuilt = rebuiltResult.take_value();
    m_graph = std::move(rebuilt->m_graph);
    m_backBuffer = rebuilt->m_backBuffer;
    m_frames = std::move(rebuilt->m_frames);
    m_diagnostics = std::move(rebuilt->m_diagnostics);
    m_pipelineManager = rebuilt->m_pipelineManager;
    m_poolLeases = std::move(rebuilt->m_poolLeases);
    m_externalBindings = std::move(rebuilt->m_externalBindings);
    m_isPrepared = std::move(rebuilt->m_isPrepared);
    m_swapChain = swapChain;
    return build_execution_cache();
}

/// @brief GPU 完了後に枠の Resource を解放する
Result<void> DX12MainFrameGraph::shutdown()
{
    if (!m_frames)
    {
        m_swapChain = nullptr;
        return Result<void>::success();
    }
    for (std::size_t index = 0; index < m_poolLeases.size(); ++index)
    {
        if (m_isPrepared[index] || !m_poolLeases[index].empty())
        {
            return Result<void>::failure(
                {ErrorCategory::InvalidState, "DX12MainFrameGraph.shutdown.pending_submission"});
        }
    }
    // 記録中・提出済みの参照がなくなってから全描画枠を破棄する
    auto result = m_frames->shutdown();
    if (!result.has_value())
    {
        return result;
    }
    for (auto &diagnostics : m_diagnostics)
    {
        diagnostics.collect(*m_graph->plan());
    }
    m_diagnostics.clear();
    m_frames.reset();
    // GPU 完了済みの追加共有参照も、Device の Leak 検証より前に回収する
    m_latestCompletion.reset();
    m_pipelineManager = nullptr;
    m_poolLeases.clear();
    m_poolResourceIndices.clear();
    m_externalBindings.clear();
    m_isPrepared.clear();
    m_prepared.clear();
    m_callbacks.clear();
    m_recordingContexts.clear();
    m_initialRecorded.clear();
    m_frameRecordDurations.clear();
    m_queueByPass.clear();
    m_fenceByPass.clear();
    m_graph.reset();
    m_swapChain = nullptr;
    return Result<void>::success();
}
} // namespace cue::dx12

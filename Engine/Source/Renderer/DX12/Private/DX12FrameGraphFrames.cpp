#include <DX12/DX12FrameGraphFrames.h>

#include <algorithm>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include <DX12/DX12FrameGraphResources.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12RenderDevice.h>
#include <Platform/Diagnostics.h>
#include <Profiler/TimingTrace.h>

namespace cue::dx12
{
namespace
{
/// @brief 外部 Texture が Graph の宣言と View の用途に一致するか調べる
bool matches_imported_texture(const FrameGraphResourcePlan &a_planned, ID3D12Resource &a_resource, bool a_needsRtv,
                              bool a_needsSrv, bool a_needsDsv) noexcept
{
    const auto native = a_resource.GetDesc();
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    switch (a_planned.textureDesc.format)
    {
    case GpuTextureFormat::Rgba8Unorm:
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
        break;
    case GpuTextureFormat::Bgra8Unorm:
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
        break;
    case GpuTextureFormat::Rgba16Float:
        format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        break;
    case GpuTextureFormat::R32Float:
        format = DXGI_FORMAT_R32_FLOAT;
        break;
    case GpuTextureFormat::Rg32Uint:
        format = DXGI_FORMAT_R32G32_UINT;
        break;
    case GpuTextureFormat::D32Float:
        format = a_planned.textureDesc.isShaderReadable ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_D32_FLOAT;
        break;
    default:
        return false;
    }
    return native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && native.Width == a_planned.textureDesc.width &&
           native.Height == a_planned.textureDesc.height && native.MipLevels == a_planned.textureDesc.mipLevels &&
           native.DepthOrArraySize == 1 && native.SampleDesc.Count == 1 && native.Format == format &&
           (!a_needsRtv || (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) &&
           (!a_needsSrv || (native.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0) &&
           (!a_needsDsv || (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0);
}
} // namespace

/// @brief create の内部でだけ空の枠配列を構築する
DX12FrameGraphFrames::DX12FrameGraphFrames(CreateToken) noexcept
{
}

/// @brief 一時 Texture の View を作り、外部 Texture の View Slot を枠ごとに予約する
Result<std::unique_ptr<DX12FrameGraphFrames>> DX12FrameGraphFrames::create(const DX12ResourceContext &a_resources,
                                                                           const FrameGraphPlan &a_plan,
                                                                           DX12FrameGraphFramesConfig a_config,
                                                                           Profiler *a_profiler)
{
    using FramesResult = Result<std::unique_ptr<DX12FrameGraphFrames>>;
    auto &device = a_resources.get_render_device();
    auto &viewManager = a_resources.get_view_manager();
    const auto frameCount = a_config.frameCount;
    const auto borrowedRtvResource = a_config.borrowedRtvResource;
    if (!device.device() || a_plan.id() == 0 || frameCount == 0 || viewManager.device() != device.device() ||
        (borrowedRtvResource.is_valid() &&
         (borrowedRtvResource.index >= a_plan.resources().size() ||
          a_plan.resources()[borrowedRtvResource.index].handle.graphId != borrowedRtvResource.graphId ||
          !a_plan.resources()[borrowedRtvResource.index].isImported)))
    {
        return FramesResult::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.create"});
    }

    try
    {
        std::vector<bool> needsRtv(a_plan.resources().size(), false);
        std::vector<bool> needsSrv(a_plan.resources().size(), false);
        std::vector<bool> needsDsv(a_plan.resources().size(), false);
        // Shader から読む一時 Texture に SRV が必要かを先に集める
        for (const auto &planned : a_plan.resources())
        {
            if (!planned.isImported && planned.kind == GpuResourceKind::Texture2D &&
                planned.textureDesc.isShaderReadable)
            {
                needsSrv[planned.handle.index] = true;
            }
        }
        // 各 Pass の使用宣言から RTV / SRV の必要性を決める
        for (const auto &pass : a_plan.passes())
        {
            for (const auto &use : pass.uses)
            {
                if (use.resource.index >= a_plan.resources().size() ||
                    a_plan.resources()[use.resource.index].kind != GpuResourceKind::Texture2D)
                {
                    continue;
                }
                if (use.state == FrameGraphResourceState::DepthRead || use.state == FrameGraphResourceState::DepthWrite)
                    needsDsv[use.resource.index] = true;
                if (use.state == FrameGraphResourceState::RenderTarget)
                {
                    needsRtv[use.resource.index] = true;
                }
                if (use.state == FrameGraphResourceState::ShaderRead ||
                    use.state == FrameGraphResourceState::PixelShaderRead ||
                    use.state == FrameGraphResourceState::NonPixelShaderRead)
                {
                    needsSrv[use.resource.index] = true;
                }
            }
        }
        auto frames = std::make_unique<DX12FrameGraphFrames>(CreateToken{});
        if (!a_profiler)
        {
            frames->m_ownedProfiler = std::make_unique<Profiler>();
            a_profiler = frames->m_ownedProfiler.get();
        }
        frames->m_viewManager = &viewManager;
        frames->m_device = &device;
        frames->m_borrowedRtvResource = borrowedRtvResource;
        frames->m_graphId = a_plan.resources().empty() ? 0 : a_plan.resources().front().handle.graphId;
        frames->m_frames.resize(frameCount);
        frames->m_passTimings.reserve(a_plan.passes().size());
        for (const auto &pass : a_plan.passes())
        {
            // Pass ごとの独立した履歴を登録し、GPU 完了後の標本だけを Profiler へ渡す
            frames->m_passTimings.push_back(a_profiler->create_metric("GPU." + pass.name));
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
        if (SUCCEEDED(device.device()->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))))
            frames->m_timestampSupported[2] = options.CopyQueueTimestampQueriesSupported != FALSE;
        if (a_plan.passes().size() > (std::numeric_limits<UINT>::max)() / 2)
            return FramesResult::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.query_count"});
        // GPU が同時に参照できる各枠へ物理資源と計測領域を用意する
        for (auto &frame : frames->m_frames)
        {
            frame.views.resize(a_plan.resources().size());
            frame.recordedPasses.resize(a_plan.passes().size(), false);
            for (const auto &pass : a_plan.passes())
                frame.timings.push_back({pass.name, pass.queue, {}, false});
            if (!a_plan.passes().empty())
            {
                const UINT queryCount = static_cast<UINT>(a_plan.passes().size() * 2);
                // 実際に使う Queue 種類ごとに Timestamp Query Heap を作る
                for (std::size_t type = 0; type < frame.queries.size(); ++type)
                {
                    if (!frames->m_timestampSupported[type] ||
                        std::none_of(a_plan.passes().begin(), a_plan.passes().end(), [type](const auto &a_pass)
                                     { return static_cast<std::size_t>(a_pass.queue) == type; }))
                        continue;
                    D3D12_QUERY_HEAP_DESC queryDesc{};
                    queryDesc.Count = queryCount;
                    queryDesc.Type =
                        type == 2 ? D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP : D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                    const auto created =
                        // GPU Timestamp の Query 格納領域を生成する
                        device.device()->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&frame.queries[type]));
                    if (FAILED(created))
                        return FramesResult::failure(
                            {ErrorCategory::PlatformFailure, "ID3D12Device.CreateQueryHeap", created});
                    const auto named =
                        frame.queries[type]->SetName((L"FrameGraph Timestamp " + std::to_wstring(type)).c_str());
                    if (FAILED(named))
                        return FramesResult::failure(
                            {ErrorCategory::PlatformFailure, "ID3D12QueryHeap.SetName", named});
                }
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC readback{};
                readback.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                readback.Width = queryCount * sizeof(std::uint64_t);
                readback.Height = 1;
                readback.DepthOrArraySize = 1;
                readback.MipLevels = 1;
                readback.SampleDesc.Count = 1;
                readback.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                // 各 Queue の計測結果を CPU へ戻す Readback Buffer を用意する
                for (std::size_t type = 0; type < frame.timestampReadbacks.size(); ++type)
                {
                    if (!frame.queries[type])
                        continue;
                    // 専用 Heap と GPU Resource をまとめて生成する
                    const auto created = device.device()->CreateCommittedResource(
                        &heap, D3D12_HEAP_FLAG_NONE, &readback, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(&frame.timestampReadbacks[type]));
                    if (FAILED(created))
                        return FramesResult::failure(
                            {ErrorCategory::PlatformFailure, "ID3D12Device.CreateTimestampReadback", created});
                    const auto named = frame.timestampReadbacks[type]->SetName(
                        (L"FrameGraph Timestamp Readback " + std::to_wstring(type)).c_str());
                    if (FAILED(named))
                        return FramesResult::failure(
                            {ErrorCategory::PlatformFailure, "ID3D12Resource.SetTimestampName", named});
                }
            }
            // 確定した Alias Slot の配置から、この枠の一時資源を実体化する
            auto graphResult = DX12FrameGraphResources::create(device, a_plan);
            if (!graphResult.has_value())
            {
                return FramesResult::failure(*graphResult.try_error());
            }
            frame.graph = graphResult.take_value();
            // 論理 Resource の Index と各枠の Native View を対応付ける
            for (const auto &planned : a_plan.resources())
            {
                auto &views = frame.views[planned.handle.index];
                views.isImported = planned.isImported;
                views.needsRtv = needsRtv[planned.handle.index];
                views.needsSrv = needsSrv[planned.handle.index];
                views.needsDsv = needsDsv[planned.handle.index];
                if (planned.kind != GpuResourceKind::Texture2D || !planned.firstUse)
                {
                    continue;
                }
                ID3D12Resource *native = nullptr;
                D3D12_RESOURCE_DESC nativeDesc{};
                if (!planned.isImported)
                {
                    auto *texture = frame.graph->resource(planned.handle);
                    if (!texture || !texture->resource())
                    {
                        return FramesResult::failure(
                            {ErrorCategory::InvalidState, "DX12FrameGraphFrames.create.resource"});
                    }
                    native = texture->resource();
                    nativeDesc = native->GetDesc();
                }
                if (views.needsRtv && !(planned.handle.graphId == borrowedRtvResource.graphId &&
                                        planned.handle.index == borrowedRtvResource.index))
                {
                    if (native && (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0)
                    {
                        return FramesResult::failure(
                            {ErrorCategory::InvalidState, "DX12FrameGraphFrames.create.flags"});
                    }
                    // RenderTarget として使う Texture に RTV を割り当てる
                    auto rtvResult =
                        native ? viewManager.create_rtv(*native) : viewManager.reserve(DX12ViewType::RenderTarget);
                    if (!rtvResult.has_value())
                    {
                        return FramesResult::failure(*rtvResult.try_error());
                    }
                    views.rtv = rtvResult.take_value();
                }

                if (views.needsDsv)
                {
                    auto dsvResult =
                        native ? viewManager.create_dsv(*native) : viewManager.reserve(DX12ViewType::DepthStencil);
                    if (!dsvResult.has_value())
                        return FramesResult::failure(*dsvResult.try_error());
                    views.dsv = dsvResult.take_value();
                }
                if (!views.needsSrv)
                {
                    views.isPrepared = native != nullptr;
                    continue;
                }
                // ShaderRead 用の View を同じ論理 Handle に結び付ける
                // ShaderRead として使う Texture に Shader-visible SRV を割り当てる
                auto srvResult =
                    native ? viewManager.create_srv(*native) : viewManager.reserve(DX12ViewType::ShaderResource);
                if (!srvResult.has_value())
                {
                    return FramesResult::failure(*srvResult.try_error());
                }
                views.srv = srvResult.take_value();
                views.isPrepared = native != nullptr;
            }
        }
        return FramesResult::success(std::move(frames));
    }
    catch (const std::bad_alloc &)
    {
        return FramesResult::failure({ErrorCategory::PlatformFailure, "DX12FrameGraphFrames.create.allocation"});
    }
}

/// @brief 明示停止のない経路でも GPU 完了より前に Descriptor を返さない
DX12FrameGraphFrames::~DX12FrameGraphFrames()
{
    auto result = shutdown();
    if (!result.has_value())
    {
        report_log_error("DX12FrameGraphFrames.shutdown", *result.try_error(), LogLevel::Fatal);
        std::terminate();
    }
}

/// @brief 同一枠の前回提出が完了してから記録を許可する
Result<bool> DX12FrameGraphFrames::is_frame_ready(std::uint32_t a_frameIndex) const
{
    if (m_isClosed || a_frameIndex >= m_frames.size())
    {
        return Result<bool>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.is_frame_ready"});
    }
    const auto &completion = m_frames[a_frameIndex].completion;
    return completion ? completion->completion_status() : Result<bool>::success(true);
}

/// @brief 前回提出を待って Timestamp と物理枠を再利用する
Result<void> DX12FrameGraphFrames::begin_frame(std::uint32_t a_frameIndex)
{
    if (m_isClosed || a_frameIndex >= m_frames.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.begin_frame"});
    }
    auto &frame = m_frames[a_frameIndex];
    frame.hasGpuSample = false;
    if (frame.completion)
    {
        // 前回の提出完了後にだけ、この枠の計測値と View を再利用する
        auto waitResult = frame.completion->wait();
        if (!waitResult.has_value())
        {
            return waitResult;
        }
#if defined(CUE_ENABLE_TIMING_TRACE)
        // 詳細 Trace の記録先は GPU Pass ごとに引き直さず、この枠の回収に使う
        auto *traceSink = timing_trace_gpu_sink();
#endif
        // Queue ごとに独立した Readback を持ち、並列 Resolve が同じ Resource へ書き込まない
        // Queue ごとの Readback から回収済みの Timestamp を読む
        for (std::size_t type = 0; type < frame.timestampReadbacks.size(); ++type)
        {
            auto &readback = frame.timestampReadbacks[type];
            const bool hasRecorded =
                std::any_of(frame.timings.begin(), frame.timings.end(),
                            [&frame, type](const auto &a_timing)
                            {
                                const auto index = static_cast<std::size_t>(&a_timing - frame.timings.data());
                                return static_cast<std::size_t>(a_timing.queue) == type && frame.recordedPasses[index];
                            });
            if (!readback || !hasRecorded)
                continue;
            const auto byteSize = frame.timings.size() * 2 * sizeof(std::uint64_t);
            const D3D12_RANGE range{0, byteSize};
            void *mapped = nullptr;
            // GPU 完了済み領域を CPU へ Map し、Tick の組を取り出す
            const auto mappedResult = readback->Map(0, &range, &mapped);
            if (FAILED(mappedResult))
                return Result<void>::failure(
                    {ErrorCategory::PlatformFailure, "ID3D12Resource.MapTimestamp", mappedResult});
            const auto *ticks = static_cast<const std::uint64_t *>(mapped);
            for (std::size_t index = 0; index < frame.timings.size(); ++index)
            {
                auto &timing = frame.timings[index];
                if (static_cast<std::size_t>(timing.queue) != type)
                    continue;
                // Queue 固有の周波数を使って Tick 差を時間へ変換する
                const auto frequency = frame.frequencies[type];
                timing.isAvailable =
                    frame.recordedPasses[index] && frequency != 0 && ticks[index * 2 + 1] >= ticks[index * 2];
                timing.duration = {};
                if (timing.isAvailable)
                {
                    const long double nanos =
                        static_cast<long double>(ticks[index * 2 + 1] - ticks[index * 2]) * 1000000000.0L / frequency;
                    if (nanos <= (std::numeric_limits<std::chrono::nanoseconds::rep>::max)())
                        timing.duration = std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(nanos));
                    else
                        timing.isAvailable = false;
#if defined(CUE_ENABLE_TRACYX)
                    if (timing.isAvailable)
                        trace_tracy_gpu_pass(timing.name, frame.logicalFrame, timing.duration);
#endif
                }
#if defined(CUE_ENABLE_TIMING_TRACE)
                if (traceSink && frame.recordedPasses[index])
                {
                    TimingTraceGpuRecord sample;
                    sample.kind = 2;
                    sample.name = timing.name.c_str();
                    sample.frame = frame.logicalFrame;
                    sample.queue = frame.queueIdentities[type];
                    sample.queueType = static_cast<std::uint32_t>(type);
                    sample.detail = index;
                    sample.beginTick = ticks[index * 2];
                    sample.endTick = ticks[index * 2 + 1];
                    sample.frequency = frequency;
                    sample.status = timing.isAvailable ? 0 : -1;
                    traceSink->recordGpu(traceSink->context, sample);
                }
#endif
            }
            // 確定した GPU 計測を各 Pass の Metric に追加する
            for (std::size_t index = 0; index < frame.timings.size(); ++index)
            {
                auto &timing = frame.timings[index];
                if (static_cast<std::size_t>(timing.queue) == type)
                {
                    if (timing.isAvailable)
                        m_passTimings[index].add(timing.duration);
                    timing.statistics = m_passTimings[index].statistics();
                }
            }
            const D3D12_RANGE written{0, 0};
            readback->Unmap(0, &written);
            frame.hasGpuSample = true;
        }
        frame.completion.reset();
    }
    std::fill(frame.recordedPasses.begin(), frame.recordedPasses.end(), false);
    // 同じ Slot を再利用するまでに旧 Binding の GPU 参照が終わった
    for (auto &views : frame.views)
    {
        if (views.isImported)
        {
            views.isPrepared = false;
            views.borrowedRtv.reset();
        }
    }
    return Result<void>::success();
}

/// @brief Copy Queue の Timestamp は Device が明示的に対応するときだけ使う
bool DX12FrameGraphFrames::timestamp_supported(QueueType a_type) const noexcept
{
    const auto index = static_cast<std::size_t>(a_type);
    return index < m_timestampSupported.size() && m_timestampSupported[index];
}

/// @brief 当該 Queue の周波数を Tick の経過時間変換に使う
void DX12FrameGraphFrames::set_timestamp_frequency(std::uint32_t a_frameIndex, QueueType a_type,
                                                   std::uint64_t a_frequency, std::uint64_t a_queueIdentity) noexcept
{
    const auto type = static_cast<std::size_t>(a_type);
    if (a_frameIndex < m_frames.size() && type < 3)
    {
        m_frames[a_frameIndex].frequencies[type] = a_frequency;
#if defined(CUE_ENABLE_TIMING_TRACE)
        m_frames[a_frameIndex].queueIdentities[type] = a_queueIdentity;
#else
        (void)a_queueIdentity;
#endif
    }
}

/// @brief Pass Payload の開始時刻を記録する
void DX12FrameGraphFrames::begin_pass(std::uint32_t a_frameIndex, std::size_t a_passIndex,
                                      ID3D12GraphicsCommandList &a_list) noexcept
{
    if (a_frameIndex >= m_frames.size() || a_passIndex >= m_frames[a_frameIndex].timings.size())
        return;
    auto &frame = m_frames[a_frameIndex];
    const auto type = static_cast<std::size_t>(frame.timings[a_passIndex].queue);
    if (frame.queries[type])
        a_list.EndQuery(frame.queries[type].Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(a_passIndex * 2));
}

/// @brief Pass Payload の二つの Query を同じ Queue で Readback へ転送する
void DX12FrameGraphFrames::end_pass(std::uint32_t a_frameIndex, std::size_t a_passIndex,
                                    ID3D12GraphicsCommandList &a_list) noexcept
{
    if (a_frameIndex >= m_frames.size() || a_passIndex >= m_frames[a_frameIndex].timings.size())
        return;
    auto &frame = m_frames[a_frameIndex];
    const auto type = static_cast<std::size_t>(frame.timings[a_passIndex].queue);
    if (!frame.queries[type] || !frame.timestampReadbacks[type])
        return;
    const UINT first = static_cast<UINT>(a_passIndex * 2);
    a_list.EndQuery(frame.queries[type].Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + 1);
    // 計測済み Query を CPU 読取り用 Buffer へ書き出す
    a_list.ResolveQueryData(frame.queries[type].Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, 2,
                            frame.timestampReadbacks[type].Get(), first * sizeof(std::uint64_t));
    frame.recordedPasses[a_passIndex] = true;
}

/// @brief 同じ枠の前回 GPU 結果が今の begin_frame で得られたか返す
bool DX12FrameGraphFrames::has_gpu_sample(std::uint32_t a_frameIndex) const noexcept
{
    return a_frameIndex < m_frames.size() && m_frames[a_frameIndex].hasGpuSample;
}

/// @brief GPU 完了済みの時間だけを所有値に複写する
std::span<const GpuPassTiming> DX12FrameGraphFrames::gpu_timings(std::uint32_t a_frameIndex) const noexcept
{
    return a_frameIndex < m_frames.size() ? std::span<const GpuPassTiming>(m_frames[a_frameIndex].timings)
                                          : std::span<const GpuPassTiming>{};
}

/// @brief 外部 Texture の実体を一括検証してから、この枠専用の Descriptor を更新する
Result<void> DX12FrameGraphFrames::prepare_imported_views(std::uint32_t a_frameIndex, const FrameGraphPlan &a_plan,
                                                          std::span<const DX12FrameGraphExternalResource> a_external,
                                                          D3D12_CPU_DESCRIPTOR_HANDLE a_borrowedRtv)
{
    if (m_isClosed || !m_device || !m_device->device() || a_frameIndex >= m_frames.size() ||
        a_plan.resources().size() != m_frames[a_frameIndex].views.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.prepare_imported_views"});
    }
    auto &frame = m_frames[a_frameIndex];
    // 提出済み枠と記録準備済み枠の Descriptor を途中で上書きしない
    if (frame.completion || std::any_of(frame.views.begin(), frame.views.end(),
                                        [](const Views &a_views) { return a_views.isImported && a_views.isPrepared; }))
    {
        return Result<void>::failure(
            {ErrorCategory::InvalidState, "DX12FrameGraphFrames.prepare_imported_views.active_frame"});
    }
    // Descriptor の一部だけを書き換えてから検証失敗しないよう、先に全実体を調べる
    // 外部 Binding の不足や形状の不一致を View 更新前に検証する
    for (const auto &planned : a_plan.resources())
    {
        const auto &views = frame.views[planned.handle.index];
        if (!planned.isImported || planned.kind != GpuResourceKind::Texture2D || !planned.firstUse ||
            (!views.needsRtv && !views.needsSrv && !views.needsDsv))
        {
            continue;
        }
        const auto binding = std::find_if(a_external.begin(), a_external.end(),
                                          [&planned](const DX12FrameGraphExternalResource &a_candidate)
                                          {
                                              return a_candidate.handle.graphId == planned.handle.graphId &&
                                                     a_candidate.handle.index == planned.handle.index;
                                          });
        if (binding == a_external.end() || !binding->resource ||
            !matches_imported_texture(planned, *binding->resource, views.needsRtv, views.needsSrv, views.needsDsv))
        {
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.prepare_imported_views.resource"});
        }
        for (const auto type : {DX12ViewType::RenderTarget, DX12ViewType::ShaderResource, DX12ViewType::DepthStencil})
        {
            if ((type == DX12ViewType::RenderTarget && !views.needsRtv) ||
                (type == DX12ViewType::ShaderResource && !views.needsSrv) ||
                (type == DX12ViewType::DepthStencil && !views.needsDsv))
            {
                continue;
            }
            // 必要な View を作れる Texture か Native 条件を確認する
            auto validation = m_viewManager->validate_texture2d(*binding->resource, type);
            if (!validation.has_value())
            {
                return validation;
            }
        }
        if (planned.handle.graphId == m_borrowedRtvResource.graphId &&
            planned.handle.index == m_borrowedRtvResource.index && views.needsRtv && a_borrowedRtv.ptr == 0)
        {
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.prepare_imported_views.borrowed_rtv"});
        }
    }
    // 検証済みの外部 Texture へ、今回の枠の Descriptor を書き直す
    for (const auto &planned : a_plan.resources())
    {
        auto &views = frame.views[planned.handle.index];
        if (!planned.isImported || planned.kind != GpuResourceKind::Texture2D || !planned.firstUse ||
            (!views.needsRtv && !views.needsSrv && !views.needsDsv))
        {
            continue;
        }
        const auto binding = std::find_if(a_external.begin(), a_external.end(),
                                          [&planned](const DX12FrameGraphExternalResource &a_candidate)
                                          {
                                              return a_candidate.handle.graphId == planned.handle.graphId &&
                                                     a_candidate.handle.index == planned.handle.index;
                                          });
        auto *native = binding->resource;
        if (views.needsRtv)
        {
            if (planned.handle.graphId == m_borrowedRtvResource.graphId &&
                planned.handle.index == m_borrowedRtvResource.index)
            {
                views.borrowedRtv = a_borrowedRtv;
            }
            else
            {
                auto writeResult = m_viewManager->write_texture2d(views.rtv, *native);
                if (!writeResult.has_value())
                {
                    return writeResult;
                }
            }
        }
        if (views.needsDsv)
        {
            auto result = m_viewManager->write_texture2d(views.dsv, *native);
            if (!result.has_value())
                return result;
        }
        if (views.needsSrv)
        {
            auto writeResult = m_viewManager->write_texture2d(views.srv, *native);
            if (!writeResult.has_value())
            {
                return writeResult;
            }
        }
        views.isPrepared = true;
    }
    return Result<void>::success();
}

/// @brief Graph Resource と枠の両方に同じ完了点を保持する
Result<void> DX12FrameGraphFrames::mark_submitted(std::uint32_t a_frameIndex,
                                                  std::shared_ptr<ICommandCompletion> a_completion)
{
    if (m_isClosed || a_frameIndex >= m_frames.size() || !a_completion || m_frames[a_frameIndex].completion)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "DX12FrameGraphFrames.mark_submitted"});
    }
    auto &frame = m_frames[a_frameIndex];
    // 一時資源の所有者へ今回の提出完了点を通知する
    auto markResult = frame.graph->mark_submitted(a_completion);
    if (!markResult.has_value())
    {
        return markResult;
    }
    frame.completion = std::move(a_completion);
#if defined(CUE_ENABLE_TIMING_TRACE) || defined(CUE_ENABLE_TRACYX)
    frame.logicalFrame = timing_trace_frame();
#endif
    return Result<void>::success();
}

/// @brief 同じ Graph の一時 Resource だけを View 検索に使う
bool DX12FrameGraphFrames::owns(std::uint32_t a_frameIndex, FrameGraphResourceHandle a_handle) const noexcept
{
    return !m_isClosed && a_handle.graphId != 0 && a_handle.graphId == m_graphId && a_frameIndex < m_frames.size() &&
           a_handle.index < m_frames[a_frameIndex].views.size();
}

/// @brief 指定枠の物理 Resource を借用する
DX12GpuResource *DX12FrameGraphFrames::resource(std::uint32_t a_frameIndex,
                                                FrameGraphResourceHandle a_handle) const noexcept
{
    return owns(a_frameIndex, a_handle) && m_frames[a_frameIndex].graph
               ? m_frames[a_frameIndex].graph->resource(a_handle)
               : nullptr;
}

/// @brief Pass 記録に必要な枠の Resource 表を貸す
DX12FrameGraphResources *DX12FrameGraphFrames::graph_resources(std::uint32_t a_frameIndex) const noexcept
{
    return !m_isClosed && a_frameIndex < m_frames.size() ? m_frames[a_frameIndex].graph.get() : nullptr;
}

/// @brief 論理 Handle に対応する RTV Slot の世代を検証する
Result<D3D12_CPU_DESCRIPTOR_HANDLE> DX12FrameGraphFrames::rtv(std::uint32_t a_frameIndex,
                                                              FrameGraphResourceHandle a_handle) const
{
    if (!owns(a_frameIndex, a_handle))
    {
        return Result<D3D12_CPU_DESCRIPTOR_HANDLE>::failure(
            {ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.rtv"});
    }
    const auto &views = m_frames[a_frameIndex].views[a_handle.index];
    if (views.isImported && !views.isPrepared)
    {
        return Result<D3D12_CPU_DESCRIPTOR_HANDLE>::failure(
            {ErrorCategory::InvalidState, "DX12FrameGraphFrames.rtv.unprepared"});
    }
    if (views.borrowedRtv)
    {
        return Result<D3D12_CPU_DESCRIPTOR_HANDLE>::success(*views.borrowedRtv);
    }
    return m_viewManager->cpu_handle(views.rtv);
}

/// @brief Depth 用 Slot の所属・世代と準備状態を検証する
Result<D3D12_CPU_DESCRIPTOR_HANDLE> DX12FrameGraphFrames::dsv(std::uint32_t a_frameIndex,
                                                              FrameGraphResourceHandle a_handle) const
{
    if (!owns(a_frameIndex, a_handle))
        return Result<D3D12_CPU_DESCRIPTOR_HANDLE>::failure(
            {ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.dsv"});
    const auto &views = m_frames[a_frameIndex].views[a_handle.index];
    if (!views.needsDsv || (views.isImported && !views.isPrepared))
        return Result<D3D12_CPU_DESCRIPTOR_HANDLE>::failure(
            {ErrorCategory::InvalidState, "DX12FrameGraphFrames.dsv.unprepared"});
    return m_viewManager->cpu_handle(views.dsv);
}

/// @brief 論理 Handle に対応する SRV Slot の世代を検証する
Result<D3D12_GPU_DESCRIPTOR_HANDLE> DX12FrameGraphFrames::srv(std::uint32_t a_frameIndex,
                                                              FrameGraphResourceHandle a_handle) const
{
    if (!owns(a_frameIndex, a_handle) || (m_frames[a_frameIndex].views[a_handle.index].isImported &&
                                          !m_frames[a_frameIndex].views[a_handle.index].isPrepared))
    {
        return Result<D3D12_GPU_DESCRIPTOR_HANDLE>::failure(
            {ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.srv"});
    }
    return m_viewManager->gpu_handle(m_frames[a_frameIndex].views[a_handle.index].srv);
}

/// @brief Shader 可視 SRV と同じ Heap を返す
ID3D12DescriptorHeap *DX12FrameGraphFrames::srv_heap() const noexcept
{
    return !m_isClosed && m_viewManager ? m_viewManager->srv_heap() : nullptr;
}

/// @brief 有効な描画枠数を返す
std::size_t DX12FrameGraphFrames::frame_count() const noexcept
{
    return m_isClosed ? 0 : m_frames.size();
}

/// @brief 全枠の GPU 完了後に Descriptor と Resource を解放する
Result<void> DX12FrameGraphFrames::shutdown()
{
    if (m_isClosed)
    {
        return Result<void>::success();
    }
#if defined(CUE_ENABLE_TIMING_TRACE) || defined(CUE_ENABLE_TRACYX)
    // 最後の枠も完了後に回収し、終了直前の GPU 標本を取りこぼさない
    if (timing_trace_gpu_sink() || tracy_is_connected())
    {
        // GPU へ提出済みの枠を回収してから Descriptor を返す
        for (std::uint32_t index = 0; index < m_frames.size(); ++index)
        {
            if (!m_frames[index].completion)
            {
                continue;
            }
            auto result = begin_frame(index);
            if (!result.has_value())
            {
                return result;
            }
        }
    }
#endif
    for (auto &frame : m_frames)
    {
        if (frame.graph)
        {
            auto result = frame.graph->shutdown();
            if (!result.has_value())
            {
                return result;
            }
        }
    }
    for (auto &frame : m_frames)
    {
        for (auto &views : frame.views)
        {
            if (views.dsv.is_valid())
            {
                auto result = m_viewManager->release(views.dsv);
                if (!result.has_value())
                    return result;
                views.dsv = {};
            }
            if (views.rtv.is_valid())
            {
                // 割り当てた RTV Slot を ViewManager へ返却する
                auto result = m_viewManager->release(views.rtv);
                if (!result.has_value())
                {
                    return result;
                }
                views.rtv = {};
            }
            if (views.srv.is_valid())
            {
                // 割り当てた SRV Slot も同じ所有先へ返却する
                auto result = m_viewManager->release(views.srv);
                if (!result.has_value())
                {
                    return result;
                }
                views.srv = {};
            }
        }
    }
    m_frames.clear();
    m_viewManager = nullptr;
    m_device = nullptr;
    m_isClosed = true;
    return Result<void>::success();
}
} // namespace cue::dx12

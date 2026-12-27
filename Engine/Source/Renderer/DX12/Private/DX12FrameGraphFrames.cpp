#include <DX12/DX12FrameGraphFrames.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <format>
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
    const auto format = native_resource_format(a_planned.textureDesc);
    if (format == DXGI_FORMAT_UNKNOWN)
    {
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

#if defined(CUE_ENABLE_TRACYX)
/// @brief Graph の構成は接続ごとに一度だけ転送し、提出と GPU 完了を論理 Frame で結ぶ
struct DX12FrameGraphFrames::TracyGraph final
{
    std::uint64_t planId = 0;
    std::optional<std::uint64_t> connection;
    std::vector<std::string> definitions;
    std::vector<FrameGraphResourceHandle> growing;
    std::uint64_t sampleFrame = 0;
    VideoMemoryBudget local;
    std::chrono::steady_clock::time_point nextQuery{};

    /// @brief 空白を含む名前は行末に保持し、制御文字が記録形式を壊さないようにする
    static std::string label(std::string_view a_name)
    {
        std::string name(a_name.substr(0, 512));
        std::replace_if(name.begin(), name.end(), [](unsigned char a_character) { return a_character < 32; }, ' ');
        return name.empty() ? "(unnamed)" : name;
    }

    /// @brief 物理配置は先頭の描画枠で調べ、Plan や Native Resource への参照を残さない
    TracyGraph(const FrameGraphPlan &a_plan, DX12FrameGraphResources &a_graph, ID3D12Device &a_device)
        : planId(a_plan.id())
    {
        const auto prefix = std::format("CueFG1 {} ", planId);
        std::vector<std::size_t> slots(a_plan.resources().size());
        for (std::size_t index = 0; index < a_plan.alias_slots().size(); ++index)
        {
            for (const auto resource : a_plan.alias_slots()[index].resources)
            {
                slots[resource.index] = index + 1;
            }
        }
        for (const auto &resource : a_plan.resources())
        {
            if (!resource.firstUse || !resource.lastUse)
            {
                continue;
            }
            std::uint64_t size = 0;
            if (resource.frameBufferSize)
            {
                growing.push_back(resource.handle);
            }
            else if (auto *physical = a_graph.resource(resource.handle); physical && physical->resource())
            {
                const auto desc = physical->resource()->GetDesc();
                const auto bytes = a_device.GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
                if (bytes != (std::numeric_limits<UINT64>::max)())
                {
                    size = bytes;
                }
            }
            const auto *kind = resource.isImported                        ? "Imported"
                               : resource.frameBufferSize                 ? "Growing"
                               : resource.kind == GpuResourceKind::Buffer ? "Buffer"
                                                                          : "Texture";
            definitions.push_back(prefix + std::format("R {} {} {} {} {} {} {}", resource.handle.index,
                                                       *resource.firstUse, *resource.lastUse, kind,
                                                       slots[resource.handle.index], size, label(resource.name)));
        }
        // 各 State は列挙値ではなく名前で伝え、Capture を後から開いても解釈を維持する
        const auto state = [](FrameGraphResourceState a_state) -> const char *
        {
            switch (a_state)
            {
            case FrameGraphResourceState::Common:
                return "Common";
            case FrameGraphResourceState::GenericRead:
                return "GenericRead";
            case FrameGraphResourceState::CopySource:
                return "CopySource";
            case FrameGraphResourceState::CopyDestination:
                return "CopyDest";
            case FrameGraphResourceState::ShaderRead:
                return "ShaderRead";
            case FrameGraphResourceState::PixelShaderRead:
                return "PixelRead";
            case FrameGraphResourceState::NonPixelShaderRead:
                return "NonPixelRead";
            case FrameGraphResourceState::UnorderedAccess:
                return "UAV";
            case FrameGraphResourceState::IndirectArgument:
                return "Indirect";
            case FrameGraphResourceState::RenderTarget:
                return "RTV";
            case FrameGraphResourceState::DepthRead:
                return "DepthRead";
            case FrameGraphResourceState::DepthWrite:
                return "DepthWrite";
            case FrameGraphResourceState::Present:
                return "Present";
            default:
                return "Unknown";
            }
        };
        const auto addBarriers =
            [&](std::size_t a_pass, const char *a_phase, const std::vector<FrameGraphBarrierPlan> &a_barriers)
        {
            for (const auto &barrier : a_barriers)
            {
                definitions.push_back(
                    prefix + std::format("B {} {} {} {} {} {}", a_pass, a_phase, barrier.resource.index,
                                         barrier.kind == FrameGraphBarrierKind::Transition ? "Transition" : "UAV",
                                         state(barrier.before), state(barrier.after)));
            }
        };
        addBarriers(0, "Initial", a_plan.initial_barriers());
        for (std::size_t index = 0; index < a_plan.passes().size(); ++index)
        {
            const auto &pass = a_plan.passes()[index];
            const auto *queue = pass.queue == QueueType::Graphics  ? "Graphics"
                                : pass.queue == QueueType::Compute ? "Compute"
                                                                   : "Copy";
            definitions.push_back(prefix +
                                  std::format("P {} {} {} {}", index, pass.handle.index, queue, label(pass.name)));
            for (const auto dependency : pass.dependencies)
            {
                definitions.push_back(prefix + std::format("D {} {}", index, dependency.index));
            }
            for (const auto &use : pass.uses)
            {
                definitions.push_back(prefix + std::format("U {} {} {} {}", index, use.resource.index,
                                                           use.access == FrameGraphAccess::Read ? "Read" : "Write",
                                                           state(use.state)));
            }
            addBarriers(index, "Before", pass.barriersBefore);
            addBarriers(index, "After", pass.barriersAfter);
        }
        if (!a_plan.passes().empty())
        {
            addBarriers(a_plan.passes().size() - 1, "Final", a_plan.final_barriers());
        }
    }

    /// @brief 実行中の枠の Buffer 容量を記録し、DXGI の予算照会は接続時と一定間隔に制限する
    void submit(std::uint64_t a_logicalFrame, std::uint32_t a_slot, DX12FrameGraphResources &a_graph,
                DX12RenderDevice &a_device)
    {
        const auto id = tracy_connection_id();
        if (connection != id)
        {
            for (const auto &record : definitions)
            {
                trace_tracy_graph(record);
            }
            connection = id;
            nextQuery = {};
        }
        const auto frameId = a_logicalFrame + 1;
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextQuery)
        {
            nextQuery = now + std::chrono::milliseconds(500);
            auto result = a_device.query_memory_budget(VideoMemorySegment::Local);
            sampleFrame = result.has_value() ? frameId : 0;
            local = result.has_value() ? result.take_value() : VideoMemoryBudget{};
        }
        std::uint64_t dynamicBytes = 0;
        for (const auto handle : growing)
        {
            if (auto *buffer = a_graph.resource(handle))
            {
                dynamicBytes += buffer->buffer_size();
            }
        }
        char record[192]{};
        const auto length =
            std::snprintf(record, sizeof(record), "CueFG1 %llu F %llu %u %llu %llu %llu %llu", planId, frameId, a_slot,
                          dynamicBytes, sampleFrame, local.currentUsageBytes, local.budgetBytes);
        if (length > 0 && static_cast<std::size_t>(length) < sizeof(record))
        {
            trace_tracy_graph({record, static_cast<std::size_t>(length)});
        }
    }

    /// @brief 同名 Pass の曖昧さを避けるため、完了後に実行順と ns を固定長の送信枠へまとめる
    void complete(std::uint64_t a_logicalFrame, std::span<const GpuPassTiming> a_timings,
                  const std::vector<bool> &a_recorded, const std::vector<DrawReadback> &a_draws) const noexcept
    {
        if (connection != tracy_connection_id())
        {
            return;
        }
        // View 名は Pass 定義から取得する。実際に描画か演算を行った Pass だけを送る
        for (std::size_t index = 0; index < a_timings.size(); ++index)
        {
            const auto &stats = a_timings[index].pipeline;
            if (!a_recorded[index] ||
                (stats.inputVertices <= 0 && stats.pixelInvocations <= 0 && stats.computeInvocations <= 0 &&
                 stats.amplificationInvocations <= 0 && stats.meshInvocations <= 0 && stats.candidateInstances < 0))
            {
                continue;
            }
            char record[384]{};
            const auto length = std::snprintf(record, sizeof(record),
                "CueFG1 %llu S %llu %zu %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld %lld",
                planId, a_logicalFrame + 1, index,
                stats.inputVertices, stats.inputPrimitives, stats.vertexInvocations, stats.pixelInvocations,
                stats.computeInvocations, stats.amplificationInvocations, stats.meshInvocations, stats.meshPrimitives,
                stats.candidateInstances, stats.submittedInstances, stats.submittedMeshlets, stats.submittedTriangles,
                a_draws[index].commands, stats.outputMeshlets);
            if (length > 0 && static_cast<std::size_t>(length) < sizeof(record))
            {
                trace_tracy_graph({record, static_cast<std::size_t>(length)});
            }
        }
        for (std::size_t index = 0; index < a_timings.size();)
        {
            char record[1024]{};
            const auto length =
                std::snprintf(record, sizeof(record), "CueFG1 %llu T %llu %zu", planId, a_logicalFrame + 1, index);
            if (length <= 0 || length > 128)
            {
                return;
            }
            auto *cursor = record + length;
            while (index < a_timings.size() && std::end(record) - cursor >= 22)
            {
                const auto &timing = a_timings[index];
                *cursor++ = ' ';
                cursor = std::to_chars(cursor, std::end(record),
                                       a_recorded[index] && timing.isAvailable ? timing.duration.count() : -1)
                             .ptr;
                ++index;
            }
            trace_tracy_graph({record, static_cast<std::size_t>(cursor - record)});
        }
    }
};
#endif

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
                {
                    needsDsv[use.resource.index] = true;
                }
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
        frames->m_collectPipelineStatistics = a_config.collectPipelineStatistics;
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
        // Tier 0 でも D3D12 Runtime が同じ API を実装する。WARP は従来の個別記録を維持する
        frames->m_supportsNativePass = !device.is_warp() &&
            SUCCEEDED(device.device()->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5)));
        D3D12_FEATURE_DATA_D3D12_OPTIONS9 options9{};
        frames->m_supportsMeshStatistics =
            SUCCEEDED(device.device()->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &options9, sizeof(options9))) &&
            options9.MeshShaderPipelineStatsSupported;
        frames->m_passTimings.reserve(a_plan.passes().size());
        for (const auto &pass : a_plan.passes())
        {
            // Pass ごとの独立した履歴を登録し、GPU 完了後の標本だけを Profiler へ渡す
            frames->m_passTimings.push_back(a_profiler->create_metric("GPU." + pass.name));
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
        if (SUCCEEDED(device.device()->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))))
        {
            frames->m_timestampSupported[2] = options.CopyQueueTimestampQueriesSupported != FALSE;
        }
        if (a_plan.passes().size() > (std::numeric_limits<UINT>::max)() / 2)
        {
            return FramesResult::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.query_count"});
        }
        // GPU が同時に参照できる各枠へ物理資源と計測領域を用意する
        for (auto &frame : frames->m_frames)
        {
            frame.views.resize(a_plan.resources().size());
            frame.recordedPasses.resize(a_plan.passes().size(), false);
            frame.recordedStatistics.resize(a_plan.passes().size(), false);
            frame.drawReadbacks.resize(a_plan.passes().size());
            for (const auto &pass : a_plan.passes())
            {
                frame.timings.push_back({pass.name, pass.queue, {}, false});
            }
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
                    {
                        continue;
                    }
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
                // Graphics Queue の描画・Dispatch に限定する。Queue をまたいだ Resolve は行わない
                bool allocateStatistics = a_config.collectPipelineStatistics;
#if defined(CUE_ENABLE_TRACYX)
                allocateStatistics = true;
#endif
                if (allocateStatistics && frame.queries[static_cast<std::size_t>(QueueType::Graphics)])
                {
                    D3D12_QUERY_HEAP_DESC desc{};
                    desc.Count = static_cast<UINT>(a_plan.passes().size());
                    desc.Type = frames->m_supportsMeshStatistics ? D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1
                                                                : D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
                    auto hr = device.device()->CreateQueryHeap(&desc, IID_PPV_ARGS(&frame.pipelineQueries));
                    if (SUCCEEDED(hr))
                    {
                        frame.pipelineQueries->SetName(L"FrameGraph Pipeline Statistics");
                        readback.Width = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) * desc.Count;
                        hr = device.device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &readback,
                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&frame.pipelineReadback));
                    }
                    if (SUCCEEDED(hr))
                    {
                        frame.pipelineReadback->SetName(L"FrameGraph Pipeline Statistics Readback");
                    }
                    else if (a_config.collectPipelineStatistics)
                    {
                        return FramesResult::failure({ErrorCategory::PlatformFailure, "FrameGraph.pipeline_stats", hr});
                    }
                    else
                    {
                        // 自動計測用のメモリ確保に失敗しても描画を継続する
                        frame.pipelineQueries.Reset();
                    }
                }
            }
            // 確定した Alias Slot の配置から、この枠の一時資源を実体化する
            auto graphResult = a_config.reuseBudgetBytes
                                   ? DX12FrameGraphResources::create(device, a_plan, *a_config.reuseBudgetBytes)
                                   : DX12FrameGraphResources::create(device, a_plan);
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
                    {
                        return FramesResult::failure(*dsvResult.try_error());
                    }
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
#if defined(CUE_ENABLE_TRACYX)
        try
        {
            frames->m_tracyGraph = std::make_unique<TracyGraph>(a_plan, *frames->m_frames.front().graph, *device.device());
        }
        catch (const std::bad_alloc &)
        {
            // 計測用メタデータが確保できない場合も Graph 本体の生成結果は保持する
        }
#endif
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
Result<void> DX12FrameGraphFrames::begin_frame(std::uint32_t a_frameIndex,
                                                std::optional<std::chrono::nanoseconds> *a_fenceWait)
{
    if (a_fenceWait)
    {
        a_fenceWait->reset();
    }
    if (m_isClosed || a_frameIndex >= m_frames.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.begin_frame"});
    }
    auto &frame = m_frames[a_frameIndex];
    frame.hasGpuSample = false;
    if (frame.completion)
    {
        // 前回の提出完了後にだけ、この枠の計測値と View を再利用する
        auto completed = frame.completion->completion_status();
        if (!completed.has_value())
        {
            return Result<void>::failure(*completed.try_error());
        }
        if (!*completed.try_value())
        {
            // 未完了の枠だけで境界を計測し、完了通知の失敗時は資源を回収しない
            const auto started = std::chrono::steady_clock::now();
            auto waitResult = frame.completion->wait();
            if (a_fenceWait)
            {
                *a_fenceWait = std::chrono::steady_clock::now() - started;
            }
            if (!waitResult.has_value())
            {
                return waitResult;
            }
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
            {
                continue;
            }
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
                {
                    continue;
                }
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
                    {
                        timing.duration = std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(nanos));
                    }
                    else
                    {
                        timing.isAvailable = false;
                    }
#if defined(CUE_ENABLE_TRACYX)
                    if (timing.isAvailable)
                    {
                        trace_tracy_gpu_pass(timing.name, frame.logicalFrame, timing.duration);
                    }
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
                    {
                        m_passTimings[index].add(timing.duration);
                    }
                    timing.statistics = m_passTimings[index].statistics();
                }
            }
            const D3D12_RANGE written{0, 0};
            readback->Unmap(0, &written);
            frame.hasGpuSample = true;
        }
        // Query が記録された枠だけを完了後に一括で読む。追加の Fence 待ちは行わない
        for (auto &timing : frame.timings)
        {
            timing.pipeline = {};
        }
        if (frame.captureStatistics && frame.pipelineReadback)
        {
            const D3D12_RANGE range{0, sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) * frame.timings.size()};
            void *mapped = nullptr;
            const auto hr = frame.pipelineReadback->Map(0, &range, &mapped);
            if (FAILED(hr))
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "FrameGraph.map_pipeline_stats", hr});
            }
            for (std::size_t index = 0; index < frame.timings.size(); ++index)
            {
                if (!frame.recordedStatistics[index])
                {
                    continue;
                }
                D3D12_QUERY_DATA_PIPELINE_STATISTICS1 data{};
                const auto bytes = m_supportsMeshStatistics ? sizeof(data) : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
                std::memcpy(&data, static_cast<const std::byte *>(mapped) + index * sizeof(data), bytes);
                auto &stats = frame.timings[index].pipeline;
                stats.inputVertices = static_cast<std::int64_t>(data.IAVertices);
                stats.inputPrimitives = static_cast<std::int64_t>(data.IAPrimitives);
                stats.vertexInvocations = static_cast<std::int64_t>(data.VSInvocations);
                stats.pixelInvocations = static_cast<std::int64_t>(data.PSInvocations);
                stats.computeInvocations = static_cast<std::int64_t>(data.CSInvocations);
                if (m_supportsMeshStatistics)
                {
                    stats.amplificationInvocations = static_cast<std::int64_t>(data.ASInvocations);
                    stats.meshInvocations = static_cast<std::int64_t>(data.MSInvocations);
                    stats.meshPrimitives = static_cast<std::int64_t>(data.MSPrimitives);
                }
                auto &draws = frame.drawReadbacks[index];
                if (draws.pages != 0)
                {
                    // 各 Page の 4 項目を 64 bit で加算する。32 bit を超えた入力は無効値にする
                    const auto pageBytes = sizeof(std::uint32_t) * 4 * draws.pages;
                    const D3D12_RANGE bytesToRead{0, pageBytes + (draws.hasMeshletOutput ? sizeof(std::uint64_t) : 0)};
                    void *records = nullptr;
                    if (SUCCEEDED(draws.buffer->resource()->Map(0, &bytesToRead, &records)))
                    {
                        const auto *items = static_cast<const std::uint32_t *>(records);
                        stats.candidateInstances = draws.candidates;
                        stats.submittedInstances = 0;
                        stats.submittedMeshlets = 0;
                        stats.submittedTriangles = 0;
                        draws.commands = 0;
                        for (std::size_t page = 0; page < draws.pages; ++page)
                        {
                            stats.submittedInstances += items[4 * page];
                            draws.commands += items[4 * page + 3];
                            const auto meshlets = items[4 * page + 1];
                            if (meshlets == UINT32_MAX)
                            {
                                stats.submittedMeshlets = -1;
                            }
                            else if (stats.submittedMeshlets >= 0)
                            {
                                stats.submittedMeshlets += meshlets;
                            }
                            const auto triangles = items[4 * page + 2];
                            if (triangles == UINT32_MAX)
                            {
                                stats.submittedTriangles = -1;
                            }
                            else if (stats.submittedTriangles >= 0)
                            {
                                stats.submittedTriangles += triangles;
                            }
                        }
                        // AS なしでは入力をそのまま処理する。AS 使用時は全 Page 合計の下位・上位 DWORD を読む
                        stats.outputMeshlets = stats.submittedMeshlets;
                        if (draws.hasMeshletOutput)
                        {
                            const auto *output = items + 4 * draws.pages;
                            stats.outputMeshlets = (std::int64_t{output[1]} << 32u) | output[0];
                        }
                        const D3D12_RANGE none{0, 0};
                        draws.buffer->resource()->Unmap(0, &none);
                    }
                }
            }
            const D3D12_RANGE written{0, 0};
            frame.pipelineReadback->Unmap(0, &written);
        }
#if defined(CUE_ENABLE_TRACYX)
        if (m_tracyGraph && frame.logicalFrame != k_unknownTimingFrame && tracy_is_connected())
        {
            m_tracyGraph->complete(frame.logicalFrame, frame.timings, frame.recordedPasses, frame.drawReadbacks);
        }
#endif
        frame.completion.reset();
    }
    std::fill(frame.recordedPasses.begin(), frame.recordedPasses.end(), false);
    std::fill(frame.recordedStatistics.begin(), frame.recordedStatistics.end(), false);
    for (auto &draws : frame.drawReadbacks)
    {
        draws.pages = 0;
        draws.commands = -1;
        draws.counts = nullptr;
        draws.meshletOutput = nullptr;
        draws.hasMeshletOutput = false;
    }
    frame.captureStatistics = m_collectPipelineStatistics;
#if defined(CUE_ENABLE_TRACYX)
    frame.captureStatistics = frame.captureStatistics || tracy_is_connected();
#endif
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

/// @brief 同じ枠で Compute と Draw の計測有無が変わらないようにする
bool DX12FrameGraphFrames::captures_statistics(std::uint32_t a_frameIndex) const noexcept
{
    return a_frameIndex < m_frames.size() && m_frames[a_frameIndex].captureStatistics &&
           m_frames[a_frameIndex].pipelineQueries;
}

/// @brief Page 数に応じた転送先を Fence 回収済みの枠に用意する
Result<void> DX12FrameGraphFrames::capture_draws(std::uint32_t a_frameIndex, std::uint32_t a_passIndex,
                                                 ID3D12Resource &a_counts, std::uint32_t a_pages,
                                                 std::uint32_t a_candidates, ID3D12Resource *a_meshletOutput)
{
    const auto pageBytes = sizeof(std::uint32_t) * 4 * a_pages;
    const auto size = pageBytes + (a_meshletOutput ? sizeof(std::uint64_t) : 0);
    if (!captures_statistics(a_frameIndex) || a_passIndex >= m_frames[a_frameIndex].drawReadbacks.size() ||
        a_pages == 0 || a_counts.GetDesc().Width < pageBytes + sizeof(std::uint32_t) * a_pages ||
        (a_meshletOutput && (a_meshletOutput->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                             a_meshletOutput->GetDesc().Width < sizeof(std::uint64_t))))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.capture_draws"});
    }
    auto &draws = m_frames[a_frameIndex].drawReadbacks[a_passIndex];
    if (!draws.buffer || draws.buffer->buffer_size() < size)
    {
        auto created = DX12GpuResource::create_buffer(*m_device->device(), {size, GpuMemoryUsage::Readback},
                                                      L"FrameGraph Indirect Statistics");
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        draws.buffer = created.take_value();
    }
    draws.pages = a_pages;
    draws.counts = &a_counts;
    draws.meshletOutput = a_meshletOutput;
    draws.hasMeshletOutput = a_meshletOutput != nullptr;
    draws.candidates = a_candidates;
    return Result<void>::success();
}

/// @brief Pass Payload の開始時刻を記録する
void DX12FrameGraphFrames::begin_pass(std::uint32_t a_frameIndex, std::size_t a_passIndex,
                                      ID3D12GraphicsCommandList &a_list) noexcept
{
    if (a_frameIndex >= m_frames.size() || a_passIndex >= m_frames[a_frameIndex].timings.size())
    {
        return;
    }
    auto &frame = m_frames[a_frameIndex];
    const auto type = static_cast<std::size_t>(frame.timings[a_passIndex].queue);
    if (frame.captureStatistics && frame.pipelineQueries && frame.timings[a_passIndex].queue == QueueType::Graphics)
    {
        const auto query = m_supportsMeshStatistics ? D3D12_QUERY_TYPE_PIPELINE_STATISTICS1
                                                    : D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
        a_list.BeginQuery(frame.pipelineQueries.Get(), query, static_cast<UINT>(a_passIndex));
        frame.recordedStatistics[a_passIndex] = true;
    }
    if (frame.queries[type])
    {
        a_list.EndQuery(frame.queries[type].Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(a_passIndex * 2));
    }
}

/// @brief Pass Payload の二つの Query を同じ Queue で Readback へ転送する
void DX12FrameGraphFrames::end_pass(std::uint32_t a_frameIndex, std::size_t a_passIndex,
                                    ID3D12GraphicsCommandList &a_list) noexcept
{
    if (a_frameIndex >= m_frames.size() || a_passIndex >= m_frames[a_frameIndex].timings.size())
    {
        return;
    }
    auto &frame = m_frames[a_frameIndex];
    const auto type = static_cast<std::size_t>(frame.timings[a_passIndex].queue);
    if (!frame.queries[type] || !frame.timestampReadbacks[type])
    {
        return;
    }
    const UINT first = static_cast<UINT>(a_passIndex * 2);
    a_list.EndQuery(frame.queries[type].Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + 1);
    if (frame.recordedStatistics[a_passIndex])
    {
        const auto query = m_supportsMeshStatistics ? D3D12_QUERY_TYPE_PIPELINE_STATISTICS1
                                                    : D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
        const auto index = static_cast<UINT>(a_passIndex);
        a_list.EndQuery(frame.pipelineQueries.Get(), query, index);
        a_list.ResolveQueryData(frame.pipelineQueries.Get(), query, index, 1, frame.pipelineReadback.Get(),
                                a_passIndex * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1));
        auto &draws = frame.drawReadbacks[a_passIndex];
        if (draws.counts)
        {
            // AS の書き込み完了も遷移で保証し、コピー後は Graph に宣言した状態へ戻す
            D3D12_RESOURCE_BARRIER barriers[2]{};
            barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[0].Transition = {draws.counts, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
            const UINT count = draws.hasMeshletOutput ? 2u : 1u;
            if (draws.hasMeshletOutput)
            {
                barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barriers[1].Transition = {draws.meshletOutput, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            }
            a_list.ResourceBarrier(count, barriers);
            const auto offset = sizeof(std::uint32_t) * draws.pages;
            a_list.CopyBufferRegion(draws.buffer->resource(), 0, draws.counts, offset, offset * 4);
            if (draws.hasMeshletOutput)
            {
                a_list.CopyBufferRegion(draws.buffer->resource(), offset * 4, draws.meshletOutput, 0,
                                        sizeof(std::uint64_t));
            }
            for (UINT index = 0; index < count; ++index)
            {
                std::swap(barriers[index].Transition.StateBefore, barriers[index].Transition.StateAfter);
            }
            a_list.ResourceBarrier(count, barriers);
            draws.counts = nullptr;
            draws.meshletOutput = nullptr;
        }
    }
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
        a_plan.resources().size() != m_frames[a_frameIndex].views.size() ||
        !m_frames[a_frameIndex].graph || !m_frames[a_frameIndex].graph->matches_plan(a_plan))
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
    DX12ImportedViewStats stats;
    for (auto &views : frame.views)
    {
        views.bindingIndex.reset();
    }
    for (std::size_t index = 0; index < a_external.size(); ++index)
    {
        const auto &binding = a_external[index];
        if (!owns(a_frameIndex, binding.handle) || !binding.resource ||
            !a_plan.resources()[binding.handle.index].isImported || frame.views[binding.handle.index].bindingIndex)
        {
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.prepare_imported_views.binding"});
        }
        frame.views[binding.handle.index].bindingIndex = index;
    }
    // 全外部 Texture の検証を先に完了し、不正な Binding を受けたときは既存の内容を維持する
    for (const auto &planned : a_plan.resources())
    {
        auto &views = frame.views[planned.handle.index];
        if (!planned.isImported || planned.kind != GpuResourceKind::Texture2D || !planned.firstUse ||
            (!views.needsRtv && !views.needsSrv && !views.needsDsv))
        {
            continue;
        }
        if (!views.bindingIndex)
        {
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.prepare_imported_views.missing"});
        }
        if (planned.handle.graphId == m_borrowedRtvResource.graphId &&
            planned.handle.index == m_borrowedRtvResource.index && views.needsRtv && a_borrowedRtv.ptr == 0)
        {
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "DX12FrameGraphFrames.prepare_imported_views.borrowed_rtv"});
        }
        const auto &binding = a_external[*views.bindingIndex];
        views.canReuse = binding.generation != 0 && views.cachedGeneration == binding.generation &&
                         views.cachedResource == binding.resource;
        if (views.canReuse)
        {
            ++stats.reused;
            continue;
        }
        ++stats.validated;
        if (!matches_imported_texture(planned, *binding.resource, views.needsRtv, views.needsSrv, views.needsDsv))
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
            auto validation = m_viewManager->validate_texture2d(*binding.resource, type);
            if (!validation.has_value())
            {
                return validation;
            }
        }
    }
    for (const auto &planned : a_plan.resources())
    {
        auto &views = frame.views[planned.handle.index];
        if (!views.isImported || !views.bindingIndex || (!views.needsRtv && !views.needsSrv && !views.needsDsv))
        {
            continue;
        }
        if (planned.handle.graphId == m_borrowedRtvResource.graphId &&
            planned.handle.index == m_borrowedRtvResource.index && views.needsRtv)
        {
            // SwapChain が所有する RTV は描画枠と独立した今回の Back Buffer から必ず借り直す
            views.borrowedRtv = a_borrowedRtv;
        }
        if (views.canReuse)
        {
            continue;
        }
        const auto &binding = a_external[*views.bindingIndex];
        // 書き込みの途中で失敗した Slot は次回すべて上書きする
        views.cachedGeneration = 0;
        for (const auto handle : {views.rtv, views.dsv, views.srv})
        {
            if (!handle.is_valid())
            {
                continue;
            }
            auto write = m_viewManager->write_texture2d(handle, *binding.resource);
            if (!write.has_value())
            {
                return write;
            }
            ++stats.writes;
        }
        views.cachedResource = binding.resource;
        views.cachedGeneration = binding.generation;
    }
    // 一部の View だけが記録可能になる状態を作らない
    for (auto &views : frame.views)
    {
        if (views.isImported && views.bindingIndex && (views.needsRtv || views.needsSrv || views.needsDsv))
        {
            views.isPrepared = true;
        }
    }
    frame.importStats = stats;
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
#if defined(CUE_ENABLE_TRACYX)
    if (m_tracyGraph && frame.logicalFrame != k_unknownTimingFrame && tracy_is_connected())
    {
        try
        {
            m_tracyGraph->submit(frame.logicalFrame, a_frameIndex, *frame.graph, *m_device);
        }
        catch (const std::bad_alloc &)
        {
            // 計測の失敗で提出済み GPU 作業の所有状態を変更しない
        }
    }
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
    if ((timing_trace_gpu_sink() || tracy_is_connected()) && !(m_device && is_device_removed(m_device->device())))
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
                // 喪失した Device の計測値は読まず、Descriptor の返却へ進む
                if (m_device && is_device_removed(m_device->device()))
                {
                    break;
                }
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
                {
                    return result;
                }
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

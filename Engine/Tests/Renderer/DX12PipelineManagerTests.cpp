#include <DX12/DX12PipelineManager.h>

#include <array>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <DX12/DX12Backend.h>
#include <DX12/DX12CommandPool.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12GpuResourcePool.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>

#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"

namespace
{
/// @brief テスト失敗の経路でも Queue の CPU 制御 Gate を解除する
struct GateRelease final
{
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    /// @brief 未完了の Queue を待つ Owner の破棄前に Gate を開く
    ~GateRelease()
    {
        if (fence)
        {
            (void)fence->Signal(1);
        }
    }
};

/// @brief DXC が本体と入れ子 Include を同じ注入 FileSystem から読み、失敗を返すことを確認する
int test_file_system(cue::dx12::DX12RenderDevice &a_device)
{
    cue::tests::TemporaryFiles fixture;
    if (!fixture.isCreated)
    {
        return __LINE__;
    }
    auto mainPath = fixture.root.join("資料/Main.hlsl");
    auto firstPath = fixture.root.join("資料/Sub/First.hlsli");
    auto secondPath = fixture.root.join("資料/Sub/Second.hlsli");
    auto emptyPath = fixture.root.join("資料/Sub/Empty.hlsli");
    if (!mainPath.has_value() || !firstPath.has_value() || !secondPath.has_value() || !emptyPath.has_value())
    {
        return __LINE__;
    }
    const std::string main = "#include \"Sub/First.hlsli\"\n[numthreads(1,1,1)] void cs_main(uint3 id : "
                             "SV_DispatchThreadID) { value(id); }\n";
    const std::string first = "#include \"Empty.hlsli\"\n#include \"Second.hlsli\"\n";
    const std::string second = "void value(uint3 id) {}\n";
    if (!fixture.files->write_all(*mainPath.try_value(), std::as_bytes(std::span(main)), true).has_value() ||
        !fixture.files->write_all(*firstPath.try_value(), std::as_bytes(std::span(first)), true).has_value() ||
        !fixture.files->write_all(*secondPath.try_value(), std::as_bytes(std::span(second)), true).has_value() ||
        !fixture.files->write_all(*emptyPath.try_value(), {}, true).has_value())
    {
        return __LINE__;
    }
    cue::tests::FileSystemProbe probe(*fixture.files);
    unsigned mainReads = 0;
    unsigned firstReads = 0;
    unsigned secondReads = 0;
    probe.onOpen = [&](const cue::Path &a_path)
    {
        mainReads += a_path.filename() == "Main.hlsl";
        firstReads += a_path.filename() == "First.hlsli";
        secondReads += a_path.filename() == "Second.hlsli";
    };
    auto created = cue::dx12::DX12PipelineManager::create(a_device, &probe);
    if (!created.has_value())
    {
        return __LINE__;
    }
    auto manager = created.take_value();
    auto directory = fixture.root.join("cache");
    if (!directory.has_value())
    {
        return __LINE__;
    }
    manager->enable_shader_cache(a_device, *directory.try_value());
    cue::ShaderCompileDesc desc{"Include test", mainPath.try_value()->utf8(), "cs_main", cue::ShaderStage::Compute};
    auto shader = manager->create_shader_blob(desc);
    if (!shader.has_value() || mainReads == 0 || firstReads == 0 || secondReads == 0)
    {
        if (!shader.has_value())
        {
            std::fprintf(stderr, "%s\n", shader.try_error()->operation.c_str());
        }
        return __LINE__;
    }
    // 同一 Compiler・再生成した Compiler・破損時のフォールバックを別々に記録する
    const auto begin = std::chrono::steady_clock::now();
    auto same = manager->create_shader_blob(desc);
    const auto memoryTime = std::chrono::steady_clock::now() - begin;
    if (!same.has_value() || manager->cache_stats().shaderMemoryHits != 1 ||
        manager->cache_stats().shaderCompilations != 1 || manager->shader_sources_changed() ||
        !manager->retire(*same.try_value()).has_value())
    {
        return __LINE__;
    }
    const auto checkNewManager = [&](bool a_hit, const cue::Path &a_cache)
    {
        auto other = cue::dx12::DX12PipelineManager::create(a_device, &probe);
        if (!other.has_value())
        {
            return false;
        }
        auto local = other.take_value();
        local->enable_shader_cache(a_device, a_cache);
        const auto started = std::chrono::steady_clock::now();
        const auto result = local->create_shader_blob(desc);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        const auto stats = local->cache_stats();
        std::printf("DXC shader hit=%llu compile=%llu time_us=%lld memory_us=%lld initial_compile_ns=%llu\n",
                    stats.shaderDiskHits, stats.shaderCompilations,
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()),
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(memoryTime).count()),
                    manager->cache_stats().shaderCompileNanoseconds);
        return result.has_value() && stats.shaderDiskHits == (a_hit ? 1u : 0u) &&
               stats.shaderCompilations == (a_hit ? 0u : 1u);
    };
    auto files = fixture.files->list_directory(*directory.try_value());
    if (!files.has_value() || !checkNewManager(true, *directory.try_value()))
    {
        return __LINE__;
    }
    bool corrupted = false;
    for (const auto &file : *files.try_value())
    {
        if (file.filename().ends_with(".pso"))
        {
            corrupted = fixture.files->write_all(file, std::as_bytes(std::span(main)), true).has_value();
        }
    }
    if (!corrupted || !checkNewManager(false, *directory.try_value()) ||
        !checkNewManager(true, *directory.try_value()) || !checkNewManager(false, *mainPath.try_value()))
    {
        return __LINE__;
    }
    auto variant = desc;
    variant.defines = {"VARIANT=2"};
    if (!manager->create_shader_blob(variant).has_value() || manager->cache_stats().shaderCompilations != 2)
    {
        return __LINE__;
    }
    // 元の Root・Blob Handle の寿命が尽きた後も PSO の生成条件は残る
    auto root = manager->create_root_signature({"Reload root"});
    if (!root.has_value())
    {
        return __LINE__;
    }
    auto pipeline = manager->create_compute_pipeline({"Reload compute", *root.try_value(), *shader.try_value()});
    if (!pipeline.has_value() || !manager->retire(*root.try_value()).has_value() ||
        !manager->retire(*shader.try_value()).has_value())
    {
        return __LINE__;
    }
    probe.failedFilename = "Main.hlsl";
    auto missingMain = manager->create_shader_blob(desc);
    if (missingMain.has_value() || missingMain.try_error()->operation != "Probe.open")
    {
        return __LINE__;
    }
    probe.failedFilename = "Second.hlsli";
    auto missingInclude = manager->create_shader_blob(desc);
    if (missingInclude.has_value() || missingInclude.try_error()->operation.find("Probe.open") == std::string::npos)
    {
        return __LINE__;
    }
    // Include の読み込み失敗なら旧 PSO を維持し、修正後も同じ Handle が使える
    auto failed = manager->reload_shaders(a_device, &probe);
    if (failed.has_value() || failed.try_error()->operation.find("Probe.open") == std::string::npos ||
        !manager->validate_bindings(*pipeline.try_value(), 0, cue::ShaderStage::Compute).has_value())
    {
        return __LINE__;
    }
    probe.failedFilename.clear();
    const std::string revised = "void value(uint3 id) { DeviceMemoryBarrier(); }\n";
    if (!fixture.files->write_all(*secondPath.try_value(), std::as_bytes(std::span(revised)), true).has_value())
    {
        return __LINE__;
    }
    if (!manager->shader_sources_changed() || manager->shader_sources_changed() ||
        !checkNewManager(false, *directory.try_value()))
    {
        return __LINE__;
    }
    auto reloaded = manager->reload_shaders(a_device, &probe);
    if (!reloaded.has_value() || *reloaded.try_value() != 1 ||
        !manager->validate_bindings(*pipeline.try_value(), 0, cue::ShaderStage::Compute).has_value())
    {
        return __LINE__;
    }
    if (!manager->create_shader_blob(desc).has_value())
    {
        return __LINE__;
    }
    const auto invalid = main + "\n#error InvalidEdit\n";
    if (!fixture.files->write_all(*mainPath.try_value(), std::as_bytes(std::span(invalid)), true).has_value() ||
        !manager->shader_sources_changed() || manager->reload_shaders(a_device, &probe).has_value() ||
        manager->shader_sources_changed() ||
        !manager->validate_bindings(*pipeline.try_value(), 0, cue::ShaderStage::Compute).has_value() ||
        !fixture.files->write_all(*mainPath.try_value(), std::as_bytes(std::span(main)), true).has_value() ||
        !manager->shader_sources_changed() || !manager->reload_shaders(a_device, &probe).has_value())
    {
        return __LINE__;
    }
    return 0;
}

/// @brief Cook 済み指定では FileSystem や DXC を使わず、Variant の欠損を完全なキーで報告する
int test_cooked_shader_source(cue::dx12::DX12RenderDevice &a_device)
{
    using namespace cue;
    cue::tests::TemporaryFiles fixture;
    if (!fixture.isCreated)
    {
        return __LINE__;
    }

    // HLSL 側へ誤って切り替わると、Compiler の生成に必要なパス取得が失敗する
    cue::tests::FileSystemProbe probe(*fixture.files);
    probe.failDirectory = true;
    probe.failRead = true;
    auto shaders = std::make_shared<const std::vector<CookedShader>>();
    auto created = dx12::DX12PipelineManager::create(a_device, &probe, std::move(shaders));
    if (!created.has_value())
    {
        return __LINE__;
    }
    auto manager = created.take_value();
    if (manager->reload_shaders(a_device, &probe).has_value())
    {
        return __LINE__;
    }
    ShaderCompileDesc desc{"Missing Variant", "Hlsl/StaticMesh.hlsl", "vs_main", ShaderStage::Vertex};
    desc.defines = {"MODE=1", "USE_UV"};
    auto missing = manager->create_shader_blob(desc);
    if (missing.has_value() || missing.try_error()->operation !=
        "DX12PipelineManager.cooked_shader_missing:Hlsl/StaticMesh.hlsl|vs_main|vs_6_0|MODE=1|USE_UV")
    {
        return __LINE__;
    }
    desc.targetProfile = "ps_6_0";
    auto wrongStage = manager->create_shader_blob(desc);
    if (wrongStage.has_value() || wrongStage.try_error()->operation != "DX12PipelineManager.cooked_shader_desc")
    {
        return __LINE__;
    }
    return 0;
}

/// @brief 共通 Heap に置いた CBV / Structured SRV / Raw UAV の範囲と実 Fence による寿命を検証する
int test_buffer_tables()
{
    using namespace cue;
    using namespace cue::dx12;
    DX12DescriptorHeapConfig config;
    config.shaderViewCapacity = 3;
    auto created = DX12Backend::create(AdapterSelection::Warp, config);
    if (!created.has_value())
    {
        return __LINE__;
    }
    auto backend = created.take_value();
    auto *pool = dynamic_cast<DX12GpuResourcePool *>(backend->get_resource_pool());
    auto &pipelines = backend->get_resource_context()->get_pipeline_manager();
    auto *device = backend->get_resource_context()->get_render_device().device();
    RootSignatureDesc desc;
    desc.parameters = {{RootParameterType::CbvTable}, {RootParameterType::SrvTable}, {RootParameterType::UavTable}};
    auto root = pipelines.create_root_signature(desc);
    auto shader = pipelines.create_shader_blob({"View CS", CUE_TEST_SHADER_PATH, "cs_views", ShaderStage::Compute});
    if (!pool || !root.has_value() || !shader.has_value())
    {
        return __LINE__;
    }
    auto pso = pipelines.create_compute_pipeline({"Buffer tables", *root.try_value(), *shader.try_value()});
    auto upload = pool->create_buffer({512, GpuMemoryUsage::Upload});
    auto output = pool->create_transient_buffer({64, GpuMemoryUsage::Default, true});
    auto readback = DX12GpuResource::create_buffer(*device, {4, GpuMemoryUsage::Readback});
    if (!pso.has_value() || !upload.has_value() || !output.has_value() || !readback.has_value())
    {
        return __LINE__;
    }
    const auto inputId = upload.take_value();
    const auto outputId = output.take_value();
    auto cbv =
        pool->create_buffer_view(inputId, {GpuViewType::ConstantBuffer, GpuBufferViewFormat::Constant, 256, 256});
    auto srv =
        pool->create_buffer_view(inputId, {GpuViewType::ShaderResource, GpuBufferViewFormat::Structured, 16, 8, 8});
    const GpuBufferViewDesc raw{GpuViewType::UnorderedAccess, GpuBufferViewFormat::Raw, 16, 16};
    auto uav = pool->create_buffer_view(outputId, raw);
    auto write = pool->acquire(inputId, GpuResourceAccess::Write);
    if (!cbv.has_value() || !srv.has_value() || !uav.has_value() || !write.has_value())
    {
        return __LINE__;
    }
    {
        auto writer = write.take_value();
        auto *buffer = static_cast<DX12GpuResource *>(writer->resource());
        const std::array<std::uint32_t, 2> values{11, 37};
        const std::uint32_t addend = 5;
        if (!buffer->write(16, std::as_bytes(std::span{values})).has_value() ||
            !buffer->write(256, std::as_bytes(std::span{&addend, 1})).has_value())
        {
            return __LINE__;
        }
    }
    auto inputResult = pool->acquire(inputId, GpuResourceAccess::Read);
    auto targetResult = pool->acquire(outputId, GpuResourceAccess::Write);
    auto commandResult = backend->get_command_pool()->acquire(QueueType::Compute);
    auto queueResult = backend->get_queue_pool()->acquire(QueueType::Compute);
    if (!inputResult.has_value() || !targetResult.has_value() || !commandResult.has_value() || !queueResult.has_value())
    {
        return __LINE__;
    }
    auto input = inputResult.take_value();
    auto target = targetResult.take_value();
    auto command = commandResult.take_value();
    auto queue = queueResult.take_value();
    auto *context = dynamic_cast<DX12GpuCommandContext *>(command.get());
    auto *nativeQueue = dynamic_cast<DX12GpuCommandQueue *>(queue.get());
    auto b = pool->borrow_view(*input, *cbv.try_value());
    auto t = pool->borrow_view(*input, *srv.try_value());
    auto u = pool->borrow_view(*target, *uav.try_value());
    if (!context || !nativeQueue || !b.has_value() || !t.has_value() || !u.has_value() ||
        !pipelines.bind_compute(*context, *pso.try_value()).has_value())
    {
        return __LINE__;
    }
    auto *heap = b.try_value()->heap;
    if (!heap || heap != t.try_value()->heap || heap != u.try_value()->heap)
    {
        return __LINE__;
    }
    auto *list = context->command_list();
    auto *destination = static_cast<DX12GpuResource *>(target->resource())->resource();
    list->SetDescriptorHeaps(1, &heap);
    list->SetComputeRootDescriptorTable(0, b.try_value()->gpu);
    list->SetComputeRootDescriptorTable(1, t.try_value()->gpu);
    list->SetComputeRootDescriptorTable(2, u.try_value()->gpu);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {destination, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(1, &barrier);
    list->Dispatch(1, 1, 1);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion((*readback.try_value())->resource(), 0, destination, raw.byteOffset, sizeof(std::uint32_t));

    // Queue を止めてから提出し、高速な GPU でも再利用拒否を確実に検証する
    GateRelease gate;
    if (!command->close().has_value() ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.fence))) ||
        FAILED(nativeQueue->command_queue()->Wait(gate.fence.Get(), 1)))
    {
        return __LINE__;
    }
    auto submitted = backend->get_command_pool()->submit(*queue, *command);
    if (!submitted.has_value())
    {
        return __LINE__;
    }
    std::shared_ptr<ICommandCompletion> completion = submitted.take_value();
    const bool registered =
        input->mark_submitted(completion).has_value() && target->mark_submitted(completion).has_value();
    const bool refusesReuse = !pool->borrow_view(*target, *uav.try_value()).has_value();
    input.reset();
    target.reset();
    const bool busy =
        !pool->release_view(*cbv.try_value()).has_value() && !pool->release_view(*srv.try_value()).has_value() &&
        !pool->release_view(*uav.try_value()).has_value() && !pool->create_buffer_view(outputId, raw).has_value();
    if (FAILED(gate.fence->Signal(1)) || !completion->wait().has_value() || !registered || !refusesReuse || !busy)
    {
        return __LINE__;
    }
    std::uint32_t value = 0;
    if (!(*readback.try_value())->read(0, std::as_writable_bytes(std::span{&value, 1})).has_value() || value != 42 ||
        !pool->release_view(*cbv.try_value()).has_value() || !pool->release_view(*srv.try_value()).has_value() ||
        !pool->release_view(*uav.try_value()).has_value() || !pool->retire(inputId).has_value() ||
        !pool->retire(outputId).has_value())
    {
        return __LINE__;
    }
    return 0;
}

/// @brief 無効な Handle と Shader 失敗を検証し、Manager 破棄後に提出済み PSO で GPU 書込みを行う
int run_tests(bool a_hardware)
{
    using namespace cue;
    using namespace cue::dx12;
    auto deviceResult = DX12RenderDevice::create(a_hardware ? AdapterSelection::HardwareOnly : AdapterSelection::Warp);
    if (!deviceResult.has_value())
    {
        return __LINE__;
    }
    auto device = deviceResult.take_value();
    if (const auto result = test_file_system(*device))
    {
        return result;
    }
    if (const auto result = test_cooked_shader_source(*device))
    {
        return result;
    }
    auto managerResult = DX12PipelineManager::create(*device);
    auto otherResult = DX12PipelineManager::create(*device);
    if (!managerResult.has_value() || !otherResult.has_value())
    {
        return __LINE__;
    }
    auto manager = managerResult.take_value();
    auto other = otherResult.take_value();
    ShaderCompileDesc bad{"Missing", "Hlsl/missing.hlsl", "vs_main", ShaderStage::Vertex};
    if (manager->create_shader_blob(bad).has_value())
    {
        return __LINE__;
    }
    bad.filePath = "Hlsl/FullscreenTriangle.hlsl";
    bad.entryPoint = "missing_entry";
    auto failed = manager->create_shader_blob(bad);
    if (failed.has_value() || failed.try_error()->operation.find("DXC.Compile") == std::string::npos)
    {
        return __LINE__;
    }
    bad.entryPoint = "vs_main";
    bad.targetProfile = "ps_6_0";
    if (manager->create_shader_blob(bad).has_value())
    {
        return __LINE__;
    }
    bad.targetProfile.clear();
    bad.filePath = std::string("Hlsl/test") + '\0' + ".hlsl";
    if (manager->create_shader_blob(bad).has_value())
    {
        return __LINE__;
    }
    RootSignatureDesc invalid;
    invalid.parameters.push_back({static_cast<RootParameterType>(255)});
    if (manager->create_root_signature(invalid).has_value())
    {
        return __LINE__;
    }
    invalid.parameters[0] = {RootParameterType::SrvTable, ShaderVisibility::Pixel, 0, 0, 0};
    if (manager->create_root_signature(invalid).has_value())
    {
        return __LINE__;
    }
    // 規定外の倍率は Native の署名作成前に拒否し、失敗後も同じ Manager で再試行できる
    RootSignatureDesc filtering;
    filtering.samplers.push_back({});
    filtering.samplers.front().maxAnisotropy = 2;
    if (manager->create_root_signature(filtering).has_value())
    {
        return __LINE__;
    }
    filtering.samplers.front().filter = SamplerFilter::Anisotropic;
    for (const auto limit : {0u, 17u})
    {
        filtering.samplers.front().maxAnisotropy = limit;
        if (manager->create_root_signature(filtering).has_value())
        {
            return __LINE__;
        }
    }
    RootSignatureDesc graphicsRoot;
    graphicsRoot.parameters.push_back({RootParameterType::SrvTable, ShaderVisibility::Pixel});
    graphicsRoot.samplers.push_back({});
    auto rootResult = manager->create_root_signature(graphicsRoot);
    auto foreignRootResult = other->create_root_signature(graphicsRoot);
    auto vsResult = manager->create_shader_blob({"VS", "Hlsl/FullscreenTriangle.hlsl", "vs_main", ShaderStage::Vertex});
    auto psResult = manager->create_shader_blob({"PS", "Hlsl/FullscreenTriangle.hlsl", "ps_main", ShaderStage::Pixel});
    if (!rootResult.has_value() || !foreignRootResult.has_value() || !vsResult.has_value() || !psResult.has_value())
    {
        return __LINE__;
    }
    const auto root = rootResult.take_value();
    const auto vs = vsResult.take_value();
    const auto ps = psResult.take_value();
    GraphicsPipelineStateDesc desc;
    desc.rootSignature = root;
    desc.vertexShader = vs;
    desc.pixelShader = ps;
    auto graphicsResult = manager->create_graphics_pipeline(desc);
    if (!graphicsResult.has_value())
    {
        return __LINE__;
    }
    const auto graphics = graphicsResult.take_value();
    const auto beforeSharing = manager->cache_stats();
    graphicsRoot.name = "Same root with another diagnostic name";
    auto sharedRoot = manager->create_root_signature(graphicsRoot);
    auto sharedVs = manager->create_shader_blob({"Other VS", "Hlsl/FullscreenTriangle.hlsl", "vs_main",
                                                  ShaderStage::Vertex});
    if (!sharedRoot.has_value() || !sharedVs.has_value() || sharedRoot.try_value()->index == root.index)
    {
        return __LINE__;
    }
    // Handle、Bytecode を得た Shader Handle、診断名、無効な Depth 設定に依存せず共有する
    auto sharedDesc = desc;
    sharedDesc.name = "Same graphics settings with another diagnostic name";
    sharedDesc.rootSignature = *sharedRoot.try_value();
    sharedDesc.vertexShader = *sharedVs.try_value();
    sharedDesc.depthFormat = GpuTextureFormat::Rgba8Unorm;
    auto sharedGraphics = manager->create_graphics_pipeline(sharedDesc);
    const auto afterSharing = manager->cache_stats();
    if (!sharedGraphics.has_value() || sharedGraphics.try_value()->index == graphics.index ||
        afterSharing.rootHits != beforeSharing.rootHits + 1 ||
        afterSharing.rootMisses != beforeSharing.rootMisses ||
        afterSharing.pipelineHits != beforeSharing.pipelineHits + 1 ||
        afterSharing.pipelineMisses != beforeSharing.pipelineMisses)
    {
        return __LINE__;
    }
    sharedDesc.cullMode = CullMode::Back;
    auto differentGraphics = manager->create_graphics_pipeline(sharedDesc);
    if (!differentGraphics.has_value() || manager->cache_stats().pipelineMisses != afterSharing.pipelineMisses + 1 ||
        !manager->retire(*sharedRoot.try_value()).has_value() || !manager->retire(*sharedVs.try_value()).has_value() ||
        !manager->retire(*sharedGraphics.try_value()).has_value() ||
        manager->validate_texture_binding(*sharedGraphics.try_value(), 0).has_value() ||
        !manager->validate_texture_binding(graphics, 0).has_value() ||
        !manager->retire(*differentGraphics.try_value()).has_value())
    {
        return __LINE__;
    }
    // 同じ Line 設定でも AA の有無で PSO を分け、AA 有効の PSO は再利用する
    auto lineDesc = desc;
    lineDesc.topology = PrimitiveTopology::Line;
    lineDesc.isAlphaBlendEnabled = true;
    const auto beforeLineAa = manager->cache_stats();
    auto aliasedLine = manager->create_graphics_pipeline(lineDesc);
    lineDesc.isLineAntialiasingEnabled = true;
    auto antialiasedLine = manager->create_graphics_pipeline(lineDesc);
    auto sharedAntialiasedLine = manager->create_graphics_pipeline(lineDesc);
    const auto afterLineAa = manager->cache_stats();
    if (!aliasedLine.has_value() || !antialiasedLine.has_value() || !sharedAntialiasedLine.has_value() ||
        afterLineAa.pipelineMisses != beforeLineAa.pipelineMisses + 2 ||
        afterLineAa.pipelineHits != beforeLineAa.pipelineHits + 1 ||
        !manager->retire(*aliasedLine.try_value()).has_value() ||
        !manager->retire(*antialiasedLine.try_value()).has_value() ||
        !manager->retire(*sharedAntialiasedLine.try_value()).has_value())
    {
        return __LINE__;
    }
    // Shader と Target が同じでも、色の Blend 係数が違えば別個の PSO を使う
    auto blendDesc = desc;
    const auto beforeBlendModes = manager->cache_stats();
    blendDesc.isAlphaBlendEnabled = true;
    auto alpha = manager->create_graphics_pipeline(blendDesc);
    blendDesc.isAlphaBlendEnabled = false;
    blendDesc.isAdditiveBlendEnabled = true;
    auto additive = manager->create_graphics_pipeline(blendDesc);
    blendDesc.isAdditiveBlendEnabled = false;
    blendDesc.isPremultipliedAlphaBlendEnabled = true;
    auto premultiplied = manager->create_graphics_pipeline(blendDesc);
    auto sharedPremultiplied = manager->create_graphics_pipeline(blendDesc);
    const auto afterBlendModes = manager->cache_stats();
    if (!alpha.has_value() || !additive.has_value() || !premultiplied.has_value() ||
        !sharedPremultiplied.has_value() || afterBlendModes.pipelineMisses != beforeBlendModes.pipelineMisses + 3 ||
        afterBlendModes.pipelineHits != beforeBlendModes.pipelineHits + 1 ||
        !manager->retire(*alpha.try_value()).has_value() || !manager->retire(*additive.try_value()).has_value() ||
        !manager->retire(*premultiplied.try_value()).has_value() ||
        !manager->retire(*sharedPremultiplied.try_value()).has_value())
    {
        return __LINE__;
    }
    desc.rootSignature = foreignRootResult.take_value();
    if (manager->create_graphics_pipeline(desc).has_value())
    {
        return __LINE__;
    }
    desc.rootSignature = root;
    desc.vertexShader = ps;
    if (manager->create_graphics_pipeline(desc).has_value())
    {
        return __LINE__;
    }
    if (manager->retire(RootSignatureHandle{}).has_value() || other->retire(graphics).has_value() ||
        manager->validate_texture_binding(graphics, 1).has_value() ||
        !manager->validate_texture_binding(graphics, 0).has_value() ||
        manager->validate_bindings(graphics, {}).has_value())
    {
        return __LINE__;
    }
    auto poolResult = DX12CommandPool::create(*device);
    auto queueResult = DX12GpuCommandQueue::create(*device->device(), QueueType::Compute, 0);
    if (!poolResult.has_value() || !queueResult.has_value())
    {
        return __LINE__;
    }
    auto pool = poolResult.take_value();
    auto queue = queueResult.take_value();
    auto wrongCommandResult = pool->acquire(QueueType::Compute);
    if (!wrongCommandResult.has_value())
    {
        return __LINE__;
    }
    auto wrongCommand = wrongCommandResult.take_value();
    auto *compute = dynamic_cast<DX12GpuCommandContext *>(wrongCommand.get());
    if (!compute || manager->bind_graphics(*compute, graphics).has_value())
    {
        return __LINE__;
    }
    wrongCommand.reset();
    if (!manager->retire(graphics).has_value() || manager->retire(graphics).has_value() ||
        !manager->retire(root).has_value() || !manager->retire(vs).has_value() || !manager->retire(ps).has_value())
    {
        return __LINE__;
    }
    auto replacement = manager->create_root_signature({});
    if (!replacement.has_value() || manager->retire(root).has_value())
    {
        return __LINE__;
    }
    const auto newRoot = replacement.take_value();
    if (newRoot.index != root.index || newRoot.generation == root.generation)
    {
        return __LINE__;
    }
    if (!manager->retire(newRoot).has_value())
    {
        return __LINE__;
    }

    RootSignatureDesc computeRoot;
    computeRoot.parameters.push_back({RootParameterType::UnorderedAccess});
    auto computeRootResult = manager->create_root_signature(computeRoot);
    auto csResult = manager->create_shader_blob({"CS", CUE_TEST_SHADER_PATH, "cs_main", ShaderStage::Compute});
    if (!computeRootResult.has_value() || !csResult.has_value())
    {
        return __LINE__;
    }
    const auto cs = csResult.take_value();
    const auto csRoot = computeRootResult.take_value();
    const auto beforeConcurrent = manager->cache_stats();
    PipelineStateHandle workerHandle;
    std::barrier start(2);
    // 同じ設定への生成要求を同時に始め、Native PSO 1 個から独立した Handle を受け取る
    std::jthread worker([&] {
        start.arrive_and_wait();
        auto created = manager->create_compute_pipeline({"Compute", csRoot, cs});
        if (created.has_value())
        {
            workerHandle = created.take_value();
        }
    });
    start.arrive_and_wait();
    auto concurrent = manager->create_compute_pipeline({"Concurrent Compute", csRoot, cs});
    worker.join();
    const auto afterConcurrent = manager->cache_stats();
    if (!workerHandle.is_valid() || !concurrent.has_value() || workerHandle.index == concurrent.try_value()->index ||
        afterConcurrent.pipelineHits != beforeConcurrent.pipelineHits + 1 ||
        afterConcurrent.pipelineMisses != beforeConcurrent.pipelineMisses + 1 ||
        !manager->retire(workerHandle).has_value() || manager->validate_bindings(workerHandle, 1).has_value() ||
        !manager->validate_bindings(*concurrent.try_value(), 1).has_value() ||
        !manager->retire(*concurrent.try_value()).has_value())
    {
        return __LINE__;
    }
    // Warm-up の Handle を全て退役した状態から、描画経路用の Handle を共有 Cache で発行する
    auto warmed = manager->create_compute_pipeline({"Warmed Compute", csRoot, cs});
    if (!warmed.has_value() || manager->cache_stats().pipelineHits != afterConcurrent.pipelineHits + 1)
    {
        return __LINE__;
    }
    const auto pipeline = warmed.take_value();
    auto commandResult = pool->acquire(QueueType::Compute);
    if (!commandResult.has_value())
    {
        return __LINE__;
    }
    auto command = commandResult.take_value();
    auto *nativeCommand = dynamic_cast<DX12GpuCommandContext *>(command.get());
    if (!nativeCommand || !manager->bind_compute(*nativeCommand, pipeline).has_value() ||
        manager->bind_graphics(*nativeCommand, pipeline).has_value())
    {
        return __LINE__;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = 4;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D12Resource> output;
    // Default Buffer は Common で作り、初回の UAV 使用を明示的な Barrier で宣言する
    if (FAILED(device->device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                         D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&output))))
    {
        return __LINE__;
    }
    auto readbackResult = DX12GpuResource::create_buffer(*device->device(), {4, GpuMemoryUsage::Readback});
    if (!readbackResult.has_value())
    {
        return __LINE__;
    }
    auto readback = readbackResult.take_value();
    auto *list = nativeCommand->command_list();
    D3D12_RESOURCE_BARRIER initialBarrier{};
    initialBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    initialBarrier.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    list->ResourceBarrier(1, &initialBarrier);
    list->SetComputeRootUnorderedAccessView(0, output->GetGPUVirtualAddress());
    list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(readback->resource(), 0, output.Get(), 0, 4);
    if (!command->close().has_value())
    {
        return __LINE__;
    }
    GateRelease gate;
    if (FAILED(device->device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.fence))) ||
        FAILED(queue->command_queue()->Wait(gate.fence.Get(), 1)))
    {
        return __LINE__;
    }
    auto submitted = pool->submit(*queue, *command);
    if (!submitted.has_value())
    {
        return __LINE__;
    }
    auto completion = submitted.take_value();
    auto status = completion->completion_status();
    if (!status.has_value() || *status.try_value())
    {
        return __LINE__;
    }
    // 旧 PSO を記録した Command が GPU 上で停止した状態でも、新世代を公開できる
    auto replaced = manager->reload_shaders(*device);
    if (!replaced.has_value() || *replaced.try_value() == 0 || !manager->validate_bindings(pipeline, 1, ShaderStage::Compute).has_value())
    {
        return __LINE__;
    }
    // Queue がまだ実行できない時点で Manager と Handle を破棄し、Command の保持だけで実行する
    if (!manager->retire(pipeline).has_value() || !manager->retire(csRoot).has_value() ||
        !manager->retire(cs).has_value())
    {
        return __LINE__;
    }
    manager.reset();
    command.reset();
    if (FAILED(gate.fence->Signal(1)) || !completion->wait().has_value())
    {
        return __LINE__;
    }
    std::uint32_t value = 0;
    if (!readback->read(0, std::as_writable_bytes(std::span{&value, 1})).has_value())
    {
        return __LINE__;
    }
    const bool isCorrect = value == 0x12345678;
    if (!isCorrect || !pool->shutdown().has_value())
    {
        return __LINE__;
    }
    return 0;
}
} // namespace

/// @brief WARP と実 DXC で Pipeline の世代、Stage と GPU 完了までの寿命を検証する
int main(int a_count, char **a_args)
{
    // 同じ保存先を指定した独立 Process で実行して再起動後の DXC 呼び出し回数を確認する
    if (a_count == 3 && std::string_view(a_args[1]) == "--shader-cache")
    {
        auto path = cue::Path::create(a_args[2]);
        auto device = cue::dx12::DX12RenderDevice::create(cue::dx12::AdapterSelection::Warp);
        if (!path.has_value() || !path.try_value()->is_absolute() || !device.has_value())
        {
            return 1;
        }
        auto manager = cue::dx12::DX12PipelineManager::create(**device.try_value());
        if (!manager.has_value())
        {
            return 1;
        }
        auto &pipelines = **manager.try_value();
        pipelines.enable_shader_cache(**device.try_value(), *path.try_value());
        const auto started = std::chrono::steady_clock::now();
        for (int i = 0; i < 2; ++i)
        {
            auto shader = pipelines.create_shader_blob({"Triangle", "Hlsl/FullscreenTriangle.hlsl",
                                                         "vs_main", cue::ShaderStage::Vertex});
            if (!shader.has_value() || !pipelines.retire(*shader.try_value()).has_value())
            {
                return 1;
            }
        }
        const auto elapsed = std::chrono::steady_clock::now() - started;
        const auto stats = pipelines.cache_stats();
        std::printf("DXC disk=%llu memory=%llu compiles=%llu total_us=%lld\n", stats.shaderDiskHits,
                    stats.shaderMemoryHits, stats.shaderCompilations,
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
        return stats.shaderMemoryHits == 1 && stats.shaderCompilations + stats.shaderDiskHits == 1 ? 0 : 1;
    }
    int result = run_tests(a_count == 2 && std::string_view(a_args[1]) == "--hardware");
    if (result == 0)
    {
        result = test_buffer_tables();
    }
    if (result)
    {
        std::fprintf(stderr, "DX12PipelineManager test failed at line %d\n", result);
    }
    return result;
}

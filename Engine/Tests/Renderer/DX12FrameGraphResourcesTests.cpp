#include <DX12/DX12FrameGraphResources.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <span>
#include <vector>

#include <wrl/client.h>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>

/// @brief Resource の現在 State だけを一つの Command List 内で遷移させる
void transition(ID3D12GraphicsCommandList& a_list, ID3D12Resource& a_resource,
                D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = &a_resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = a_before;
    barrier.Transition.StateAfter = a_after;
    a_list.ResourceBarrier(1, &barrier);
}

/// @brief 一時 Buffer の UAV 書き込みを間接引数読み取りへ渡せることを確認する
bool validate_indirect_buffer(cue::dx12::DX12RenderDevice& a_device)
{
    using cue::FrameGraphAccess;
    using cue::FrameGraphResourceState;
    auto builderResult = cue::FrameGraphBuilder::create();
    if (!builderResult.has_value())
    {
        return false;
    }
    auto builder = builderResult.take_value();
    auto buffer = builder->create_inferred_buffer("Indirect", 64);
    auto texture = builder->create_transient_texture2d({4, 4});
    auto plain = builder->create_transient_buffer({64});
    auto generate = builder->add_pass("GenerateIndirect");
    auto draw = builder->add_pass("DrawIndirect");
    if (!buffer.has_value() || !texture.has_value() || !plain.has_value() || !generate.has_value() ||
        !draw.has_value())
    {
        return false;
    }
    const auto handle = buffer.take_value();
    if (builder->use(*generate.try_value(), *plain.try_value(), FrameGraphAccess::Write,
                     FrameGraphResourceState::UnorderedAccess).has_value() ||
        builder->use(*draw.try_value(), *texture.try_value(), FrameGraphAccess::Read,
                     FrameGraphResourceState::IndirectArgument).has_value() ||
        !builder->use(*generate.try_value(), handle, FrameGraphAccess::Write,
                      FrameGraphResourceState::UnorderedAccess).has_value() ||
        !builder->use(*draw.try_value(), handle, FrameGraphAccess::Read,
                      FrameGraphResourceState::IndirectArgument).has_value())
    {
        return false;
    }
    auto plan = builder->build();
    if (!plan.has_value())
    {
        return false;
    }
    const auto& barriers = plan.try_value()->passes()[1].barriersBefore;
    if (barriers.size() != 1 || barriers[0].kind != cue::FrameGraphBarrierKind::Transition ||
        barriers[0].before != FrameGraphResourceState::UnorderedAccess ||
        barriers[0].after != FrameGraphResourceState::IndirectArgument)
    {
        return false;
    }
    auto resources = cue::dx12::DX12FrameGraphResources::create(a_device, *plan.try_value());
    if (!resources.has_value())
    {
        return false;
    }
    const auto* output = (*resources.try_value())->resource(handle);
    return output && (output->resource()->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
}

/// @brief 待機せずに完了、未完了、Device Lost を再現する
class BufferCompletion final : public cue::ICommandCompletion
{
public:
    /// @brief 描画 Queue を使用する
    cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Graphics;
    }
    /// @brief 破棄前の再利用条件を制御する
    cue::Result<bool> completion_status() const override
    {
        return failed ? cue::Result<bool>::failure({cue::ErrorCategory::Fatal, "BufferCompletion.lost"})
                      : cue::Result<bool>::success(done);
    }
    /// @brief 所有者の終了時だけ安全な解放を許可する
    cue::Result<void> wait() override
    {
        if (failed)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::Fatal, "BufferCompletion.wait"});
        }
        done = true;
        return cue::Result<void>::success();
    }
    bool done = false;
    bool failed = false;
};

/// @brief 旧 Buffer は Fence が成功するまで保持し、容量・用途が一致するときだけ再利用する
bool validate_buffer_reuse(cue::dx12::DX12RenderDevice& a_device)
{
    auto started = cue::FrameGraphBuilder::create();
    if (!started.has_value())
    {
        return false;
    }
    auto builder = started.take_value();
    std::uint64_t size = 256 * 1024;
    std::uint64_t plainSize = 16;
    auto output = builder->create_growing_buffer("UAV", {16, cue::GpuMemoryUsage::Default, true},
                                                [&size] { return size; }, true);
    auto plain = builder->create_growing_buffer("Plain", {16}, [&plainSize] { return plainSize; }, true);
    auto pass = builder->add_pass("Write");
    if (!output.has_value() || !plain.has_value() || !pass.has_value() ||
        !builder->use(*pass.try_value(), *output.try_value(), cue::FrameGraphAccess::Write,
                      cue::FrameGraphResourceState::UnorderedAccess).has_value() ||
        !builder->use(*pass.try_value(), *plain.try_value(), cue::FrameGraphAccess::Write,
                      cue::FrameGraphResourceState::CopyDestination).has_value())
    {
        return false;
    }
    auto built = builder->build();
    if (!built.has_value())
    {
        return false;
    }
    const auto& plan = *built.try_value();
    auto created = cue::dx12::DX12FrameGraphResources::create(a_device, plan);
    if (!created.has_value())
    {
        return false;
    }
    auto graph = created.take_value();
    auto fence = std::make_shared<BufferCompletion>();
    if (!graph->prepare_buffers(plan).has_value() || !graph->mark_submitted(fence).has_value())
    {
        return false;
    }
    const auto handle = output.take_value();
    const auto* original = graph->resource(handle);
    size = 16;
    if (!original || graph->prepare_buffers(plan).has_value() || graph->resource(handle) != original)
    {
        return false;
    }
    fence->failed = true;
    auto lost = graph->prepare_buffers(plan);
    if (lost.has_value() || lost.try_error()->operation != "BufferCompletion.lost" || graph->cached_buffer_bytes())
    {
        return false;
    }
    fence->failed = false;
    fence->done = true;
    if (!graph->prepare_buffers(plan).has_value() || !graph->cached_buffer_bytes())
    {
        return false;
    }
    plainSize = 256 * 1024;
    if (!graph->prepare_buffers(plan).has_value() || graph->resource(*plain.try_value()) == original)
    {
        return false;
    }
    size = plainSize;
    if (!graph->prepare_buffers(plan).has_value() || graph->resource(handle) != original)
    {
        return false;
    }
    graph->set_reuse_budget(0);
    return graph->cached_buffer_bytes() == 0 && graph->resource(handle) == original;
}

/// @brief 実行順と Graph が異なっても同じ Slot を借り、未完了や仕様差、予算超過では再利用しない
bool validate_graph_reuse(cue::dx12::DX12RenderDevice &a_device)
{
    using namespace cue;
    using namespace cue::dx12;
    DX12FrameGraphResources::clear_reuse_cache(a_device);
    const auto makeGraph = [&](std::uint32_t a_width, bool a_sample, std::uint64_t a_budget,
                               FrameGraphResourceHandle &a_handle) -> std::unique_ptr<DX12FrameGraphResources>
    {
        auto created = FrameGraphBuilder::create();
        if (!created.has_value())
        {
            return {};
        }
        auto builder = created.take_value();
        auto color = builder->create_inferred_texture2d("Texture", {a_width, 16});
        auto pass = builder->add_pass("Clear");
        if (!color.has_value() || !pass.has_value())
        {
            return {};
        }
        a_handle = color.take_value();
        if (!builder->write_attachment(pass.take_value(), a_handle, {FrameGraphLoad::Clear}).has_value())
        {
            return {};
        }
        if (a_sample)
        {
            auto reader = builder->add_pass("Read");
            if (!reader.has_value() ||
                !builder->use(reader.take_value(), a_handle, FrameGraphAccess::Read,
                              FrameGraphResourceState::ShaderRead).has_value())
            {
                return {};
            }
        }
        auto plan = builder->build();
        if (!plan.has_value())
        {
            return {};
        }
        auto graph = DX12FrameGraphResources::create(a_device, *plan.try_value(), a_budget);
        if (!graph.has_value() || !(*graph.try_value())->resource(a_handle))
        {
            return {};
        }
        return graph.take_value();
    };
    constexpr std::uint64_t k_budget = 32ull * 1024 * 1024;
    FrameGraphResourceHandle first{};
    FrameGraphResourceHandle next{};
    auto original = makeGraph(16, true, k_budget, first);
    auto fence = std::make_shared<BufferCompletion>();
    if (!original || !original->mark_submitted(fence).has_value())
    {
        return false;
    }
    const auto generation = original->resource(first)->generation();
    fence->failed = true;
    const bool premature = original->shutdown().has_value();
    fence->failed = false;
    auto concurrent = makeGraph(16, true, k_budget, next);
    if (premature || !concurrent || concurrent->resource(next)->generation() == generation ||
        !original->shutdown().has_value() || !fence->done)
    {
        return false;
    }
    auto mismatch = makeGraph(16, false, k_budget, next);
    if (!mismatch || mismatch->resource(next)->generation() == generation)
    {
        return false;
    }
    auto resized = makeGraph(32, true, k_budget, next);
    if (!resized || resized->resource(next)->generation() == generation)
    {
        return false;
    }
    auto match = makeGraph(16, true, k_budget, next);
    if (!match || match->resource(first) || match->resource(next)->generation() != generation ||
        !match->shutdown().has_value())
    {
        return false;
    }
    DX12FrameGraphResources::clear_reuse_cache(a_device);
    auto reset = makeGraph(16, true, k_budget, next);
    if (!reset || reset->resource(next)->generation() == generation || !reset->shutdown().has_value())
    {
        return false;
    }
    auto disabled = makeGraph(16, true, 0, next);
    if (!disabled)
    {
        return false;
    }
    const auto disabledGeneration = disabled->resource(next)->generation();
    if (!disabled->shutdown().has_value())
    {
        return false;
    }
    auto fresh = makeGraph(16, true, k_budget, next);
    return fresh && fresh->resource(next)->generation() != disabledGeneration;
}

/// @brief WARP で Alias の同一 Offset、Activation 順、GPU Copy と Fence 回収を検証する
int main(int a_count, char **a_args)
{
    auto builderResult = cue::FrameGraphBuilder::create();
    if (!builderResult.has_value())
    {
        return 1;
    }
    auto builder = builderResult.take_value();
    auto firstResult = builder->create_transient_buffer({64});
    auto secondResult = builder->create_transient_buffer({128});
    auto concurrentResult = builder->create_transient_buffer({64});
    auto externalResult = builder->import_buffer({64}, cue::FrameGraphResourceState::Common,
                                                cue::FrameGraphResourceState::Common);
    auto writeFirstResult = builder->add_pass("WriteFirst");
    auto readFirstResult = builder->add_pass("ReadFirst");
    auto writeSecondResult = builder->add_pass("WriteSecond");
    auto readSecondResult = builder->add_pass("ReadSecond");
    if (!firstResult.has_value() || !secondResult.has_value() || !concurrentResult.has_value() ||
        !externalResult.has_value() || !writeFirstResult.has_value() || !readFirstResult.has_value() ||
        !writeSecondResult.has_value() || !readSecondResult.has_value())
    {
        return 2;
    }
    const auto first = firstResult.take_value();
    const auto second = secondResult.take_value();
    const auto concurrent = concurrentResult.take_value();
    const auto external = externalResult.take_value();
    const auto writeFirst = writeFirstResult.take_value();
    const auto readFirst = readFirstResult.take_value();
    const auto writeSecond = writeSecondResult.take_value();
    const auto readSecond = readSecondResult.take_value();
    if (!builder->use(writeFirst, first, cue::FrameGraphAccess::Write,
                      cue::FrameGraphResourceState::CopyDestination).has_value() ||
        !builder->use(readFirst, first, cue::FrameGraphAccess::Read,
                      cue::FrameGraphResourceState::CopySource).has_value() ||
        !builder->use(writeSecond, second, cue::FrameGraphAccess::Write,
                      cue::FrameGraphResourceState::CopyDestination).has_value() ||
        !builder->use(writeSecond, concurrent, cue::FrameGraphAccess::Write,
                      cue::FrameGraphResourceState::CopyDestination).has_value() ||
        !builder->use(readSecond, second, cue::FrameGraphAccess::Read,
                      cue::FrameGraphResourceState::CopySource).has_value())
    {
        return 3;
    }
    auto planResult = builder->build();
    if (!planResult.has_value())
    {
        return 4;
    }
    auto plan = planResult.take_value();
    if (plan.alias_slots().size() != 2 || plan.alias_slots()[0].resources.size() != 2 ||
        plan.alias_slots()[0].resources[0].index != first.index ||
        plan.alias_slots()[0].resources[1].index != second.index ||
        plan.alias_slots()[1].resources.size() != 1 ||
        plan.alias_slots()[1].resources[0].index != concurrent.index)
    {
        return 5;
    }

    auto deviceResult = cue::dx12::DX12RenderDevice::create(
        a_count == 2 && std::string_view(a_args[1]) == "--hardware" ? cue::dx12::AdapterSelection::HardwareOnly
                                                                    : cue::dx12::AdapterSelection::Warp);
    if (!deviceResult.has_value())
    {
        return 6;
    }
    auto device = deviceResult.take_value();
    Microsoft::WRL::ComPtr<ID3D12InfoQueue> infoQueue;
    if (SUCCEEDED(device->device()->QueryInterface(IID_PPV_ARGS(&infoQueue))))
    {
        infoQueue->ClearStoredMessages();
    }
    if (!validate_indirect_buffer(*device) || !validate_buffer_reuse(*device) || !validate_graph_reuse(*device))
    {
        return 25;
    }
    auto unsupportedBuilderResult = cue::FrameGraphBuilder::create();
    if (!unsupportedBuilderResult.has_value())
    {
        return 22;
    }
    auto unsupportedBuilder = unsupportedBuilderResult.take_value();
    auto unsupportedTextureResult = unsupportedBuilder->create_transient_texture2d({4, 4});
    auto unsupportedPassResult = unsupportedBuilder->add_pass("RenderTarget");
    if (!unsupportedTextureResult.has_value() || !unsupportedPassResult.has_value() ||
        !unsupportedBuilder->use(unsupportedPassResult.take_value(), unsupportedTextureResult.take_value(),
                                 cue::FrameGraphAccess::Write,
                                 cue::FrameGraphResourceState::RenderTarget).has_value())
    {
        return 23;
    }
    // 明示 Flag と矛盾する宣言は DX12 実体化を待たず Build で失敗する
    if (unsupportedBuilder->build().has_value())
    {
        return 24;
    }
    auto graphResult = cue::dx12::DX12FrameGraphResources::create(*device, plan);
    if (!graphResult.has_value())
    {
        return 7;
    }
    auto graph = graphResult.take_value();
    auto* firstResource = graph->resource(first);
    auto* secondResource = graph->resource(second);
    auto* concurrentResource = graph->resource(concurrent);
    if (!firstResource || !secondResource || !concurrentResource || graph->resource(external) ||
        graph->resource({first.graphId + 1, first.index}) ||
        firstResource->placement_heap() != secondResource->placement_heap() ||
        firstResource->placement_offset() != secondResource->placement_offset() ||
        (concurrentResource->placement_heap() == secondResource->placement_heap() &&
         concurrentResource->placement_offset() == secondResource->placement_offset()))
    {
        return 8;
    }
    const auto firstBarriers = graph->barriers_before_pass(0);
    const auto secondBarriers = graph->barriers_before_pass(2);
    if (firstBarriers.size() != 1 || firstBarriers[0].Aliasing.pResourceBefore ||
        firstBarriers[0].Aliasing.pResourceAfter != firstResource->resource() ||
        secondBarriers.size() != 2 ||
        secondBarriers[0].Aliasing.pResourceBefore != firstResource->resource() ||
        secondBarriers[0].Aliasing.pResourceAfter != secondResource->resource() ||
        secondBarriers[1].Aliasing.pResourceAfter != concurrentResource->resource())
    {
        return 9;
    }

    constexpr std::array<std::uint32_t, 8> k_source = {
        0x12345678, 0x9abcdef0, 0x13572468, 0xdeadbeef,
        0x24681357, 0xfedcba98, 0xabcdef01, 0x76543210};
    constexpr std::uint64_t k_segmentSize = sizeof(k_source) / 2;
    auto uploadResult = cue::dx12::DX12GpuResource::create_buffer(
        *device->device(), {sizeof(k_source), cue::GpuMemoryUsage::Upload});
    auto readbackResult = cue::dx12::DX12GpuResource::create_buffer(
        *device->device(), {sizeof(k_source), cue::GpuMemoryUsage::Readback});
    if (!uploadResult.has_value() || !readbackResult.has_value())
    {
        return 10;
    }
    auto upload = uploadResult.take_value();
    auto readback = readbackResult.take_value();
    if (!upload->write(0, std::as_bytes(std::span{k_source})).has_value())
    {
        return 11;
    }
    auto queuePoolResult = cue::dx12::DX12QueuePool::create(*device);
    auto commandPoolResult = cue::dx12::DX12CommandPool::create(*device);
    if (!queuePoolResult.has_value() || !commandPoolResult.has_value())
    {
        return 12;
    }
    auto queuePool = queuePoolResult.take_value();
    auto commandPool = commandPoolResult.take_value();
    auto queueResult = queuePool->acquire(cue::QueueType::Graphics);
    auto commandResult = commandPool->acquire(cue::QueueType::Graphics);
    if (!queueResult.has_value() || !commandResult.has_value())
    {
        return 13;
    }
    auto queue = queueResult.take_value();
    auto command = commandResult.take_value();
    auto* native = dynamic_cast<cue::dx12::DX12GpuCommandContext*>(command.get());
    if (!native || !native->command_list())
    {
        return 14;
    }
    auto& list = *native->command_list();
    list.ResourceBarrier(static_cast<UINT>(firstBarriers.size()), firstBarriers.data());
    transition(list, *firstResource->resource(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list.CopyBufferRegion(firstResource->resource(), 0, upload->resource(), 0, k_segmentSize);
    transition(list, *firstResource->resource(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list.CopyBufferRegion(readback->resource(), 0, firstResource->resource(), 0, k_segmentSize);

    list.ResourceBarrier(static_cast<UINT>(secondBarriers.size()), secondBarriers.data());
    transition(list, *secondResource->resource(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    transition(list, *concurrentResource->resource(), D3D12_RESOURCE_STATE_COMMON,
               D3D12_RESOURCE_STATE_COPY_DEST);
    list.CopyBufferRegion(secondResource->resource(), 0, upload->resource(), k_segmentSize, k_segmentSize);
    list.CopyBufferRegion(concurrentResource->resource(), 0, upload->resource(), 0, k_segmentSize);
    transition(list, *secondResource->resource(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list.CopyBufferRegion(readback->resource(), k_segmentSize, secondResource->resource(), 0, k_segmentSize);
    if (!command->close().has_value())
    {
        return 15;
    }
    auto submittedResult = commandPool->submit(*queue, *command);
    if (!submittedResult.has_value())
    {
        return 16;
    }
    std::shared_ptr<cue::ICommandCompletion> completion(submittedResult.take_value());
    if (!graph->mark_submitted(completion).has_value() || !graph->mark_submitted(completion).has_value() ||
        !graph->shutdown().has_value() || graph->resource(first))
    {
        return 17;
    }
    std::array<std::uint32_t, k_source.size()> output{};
    if (!readback->read(0, std::as_writable_bytes(std::span{output})).has_value() || output != k_source)
    {
        return 18;
    }
    command.reset();
    queue.reset();
    if (!commandPool->shutdown().has_value() || !queuePool->shutdown().has_value())
    {
        return 19;
    }
    if (infoQueue)
    {
        const std::uint64_t messageCount = infoQueue->GetNumStoredMessages();
        for (std::uint64_t index = 0; index < messageCount; ++index)
        {
            SIZE_T bytes = 0;
            if (FAILED(infoQueue->GetMessage(index, nullptr, &bytes)))
            {
                return 20;
            }
            std::vector<std::max_align_t> storage((bytes + sizeof(std::max_align_t) - 1) /
                                                   sizeof(std::max_align_t));
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (FAILED(infoQueue->GetMessage(index, message, &bytes)) ||
                message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)
            {
                return 21;
            }
        }
    }
    return 0;
}

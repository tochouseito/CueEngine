#include <DX12/DX12GpuResource.h>

#include <array>
#include <cstdint>
#include <memory>
#include <span>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>
#include <DX12/DX12ViewManager.h>

namespace
{
/// @brief 指定した Mip と Slice のみを遷移し、RTV の Clear を Readback で検証する
bool verify_texture_range(cue::dx12::DX12RenderDevice &a_device, cue::dx12::DX12GpuResource &a_texture,
                          cue::dx12::DX12BarrierMode a_mode)
{
    using namespace cue;
    using namespace cue::dx12;
    auto rtv = DX12DescriptorAllocator::create(*a_device.device(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1);
    auto srv = DX12DescriptorAllocator::create(*a_device.device(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
    auto queues = DX12QueuePool::create(a_device);
    auto commands = DX12CommandPool::create(a_device);
    if (!rtv.has_value() || !srv.has_value() || !queues.has_value() || !commands.has_value())
    {
        return false;
    }
    auto manager = DX12ViewManager::create(a_device, **rtv.try_value(), **srv.try_value());
    auto queue = (*queues.try_value())->acquire(QueueType::Graphics);
    auto command = (*commands.try_value())->acquire(QueueType::Graphics);
    if (!manager.has_value() || !queue.has_value() || !command.has_value())
    {
        return false;
    }
    auto *context = dynamic_cast<DX12GpuCommandContext *>(command.try_value()->get());
    const bool isVolume = a_texture.kind() == GpuResourceKind::Texture3D;
    const auto shape = a_texture.resource()->GetDesc();
    constexpr UINT k_mip = 1;
    constexpr UINT k_slice = 1;
    const auto subresource = k_mip + (isVolume ? 0u : k_slice * shape.MipLevels);
    const GpuTextureRange range{k_mip, 1, isVolume ? 0u : k_slice, 1};
    auto target = (*manager.try_value())->create_rtv(*a_texture.resource(), {DXGI_FORMAT_UNKNOWN, k_mip, 1, k_slice, 1});
    if (!context || !target.has_value())
    {
        return false;
    }
    auto cpu = (*manager.try_value())->cpu_handle(*target.try_value());
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    UINT64 bytes = 0;
    a_device.device()->GetCopyableFootprints(&shape, subresource, 1, 0, &destination.PlacedFootprint, nullptr, nullptr,
                                             &bytes);
    auto readback = DX12GpuResource::create_buffer(*a_device.device(), {bytes, GpuMemoryUsage::Readback});
    constexpr auto k_initial = D3D12_RESOURCE_STATE_COMMON;
    constexpr auto k_target = D3D12_RESOURCE_STATE_RENDER_TARGET;
    constexpr auto k_copy = D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (!cpu.has_value() || !readback.has_value() ||
        context->transition_texture(a_texture, k_initial, k_target, {0, 0, 0, UINT32_MAX}, a_mode).has_value() ||
        context->transition_texture(a_texture, k_initial, k_target, {k_mip, UINT32_MAX}, a_mode).has_value() ||
        (isVolume && context->transition_texture(a_texture, k_initial, k_target, {0, 1, 1, 1}, a_mode).has_value()) ||
        !context->transition_texture(a_texture, k_initial, k_target, range, a_mode).has_value())
    {
        return false;
    }

    // 配列の Slice は個別の Subresource、Volume の Z は同じ Subresource 内の Plane 位置
    constexpr float k_color[4]{1.0f, 0.0f, 1.0f, 1.0f};
    context->command_list()->ClearRenderTargetView(*cpu.try_value(), k_color, 0, nullptr);
    if (!context->transition_texture(a_texture, k_target, k_copy, range, a_mode).has_value())
    {
        return false;
    }
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = subresource;
    source.pResource = a_texture.resource();
    destination.pResource = (*readback.try_value())->resource();
    context->command_list()->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    if (!context->transition_texture(a_texture, k_copy, k_initial, range, a_mode).has_value() ||
        !context->close().has_value())
    {
        return false;
    }
    auto completion = (*commands.try_value())->submit(**queue.try_value(), *context);
    if (!completion.has_value() || !(*completion.try_value())->wait().has_value())
    {
        return false;
    }
    const auto &footprint = destination.PlacedFootprint.Footprint;
    const UINT64 offset = isVolume ? static_cast<UINT64>(footprint.RowPitch) * footprint.Height * k_slice : 0;
    std::array<std::uint32_t, 1> pixel{};
    return (*readback.try_value())->read(offset, std::as_writable_bytes(std::span{pixel})).has_value() &&
           pixel[0] == 0xffff00ff && (*manager.try_value())->release(*target.try_value()).has_value();
}
} // namespace

/// @brief WARP で Upload、Default、Readback 間の GPU コピーと Texture 生成を検証する
int main()
{
    auto deviceResult = cue::dx12::DX12RenderDevice::create(cue::dx12::AdapterSelection::Warp);
    if (!deviceResult.has_value())
    {
        return 1;
    }
    auto device = deviceResult.take_value();
    cue::GpuTexture2DDesc layers{4, 4, 2};
    layers.arraySize = 3;
    layers.isRenderTarget = true;
    layers.clearColor = {1.0f, 0.0f, 1.0f, 1.0f};
    cue::GpuTexture3DDesc volume{4, 4, 4, 2};
    volume.isRenderTarget = true;
    volume.clearColor = layers.clearColor;
    auto layersResult = cue::dx12::DX12GpuResource::create_texture2d(*device->device(), layers);
    auto volumeResult = cue::dx12::DX12GpuResource::create_texture3d(*device->device(), volume);
    if (!layersResult.has_value() || !volumeResult.has_value() ||
        !verify_texture_range(*device, **layersResult.try_value(), cue::dx12::DX12BarrierMode::Legacy) ||
        !verify_texture_range(*device, **volumeResult.try_value(), cue::dx12::DX12BarrierMode::Automatic))
    {
        return 14;
    }
    if (cue::dx12::DX12GpuResource::create_buffer(*device->device(), {0, cue::GpuMemoryUsage::Upload})
            .has_value() ||
        cue::dx12::DX12GpuResource::create_texture2d(*device->device(), {0, 1}).has_value() ||
        cue::dx12::DX12GpuResource::create_texture2d(*device->device(), {4, 4, 4}).has_value() ||
        cue::dx12::DX12GpuResource::create_texture2d(
            *device->device(), {1, 1, 1, static_cast<cue::GpuTextureFormat>(255)})
            .has_value())
    {
        return 2;
    }

    constexpr std::array<std::uint32_t, 4> k_source = {0x12345678, 0x9abcdef0, 0x13572468, 0xdeadbeef};
    constexpr std::uint64_t k_bufferSize = sizeof(k_source);
    auto uploadResult = cue::dx12::DX12GpuResource::create_buffer(
        *device->device(), {k_bufferSize, cue::GpuMemoryUsage::Upload}, L"CueEngine Resource Test Upload");
    auto gpuResult = cue::dx12::DX12GpuResource::create_buffer(
        *device->device(), {k_bufferSize, cue::GpuMemoryUsage::Default}, L"CueEngine Resource Test Default");
    auto readbackResult = cue::dx12::DX12GpuResource::create_buffer(
        *device->device(), {k_bufferSize, cue::GpuMemoryUsage::Readback}, L"CueEngine Resource Test Readback");
    auto textureResult = cue::dx12::DX12GpuResource::create_texture2d(
        *device->device(), {4, 4, 1, cue::GpuTextureFormat::Rgba8Unorm}, L"CueEngine Resource Test Texture");
    if (!uploadResult.has_value() || !gpuResult.has_value() || !readbackResult.has_value() ||
        !textureResult.has_value())
    {
        return 3;
    }
    auto upload = uploadResult.take_value();
    auto gpu = gpuResult.take_value();
    auto readback = readbackResult.take_value();
    auto texture = textureResult.take_value();
    if (texture->kind() != cue::GpuResourceKind::Texture2D ||
        texture->memory_usage() != cue::GpuMemoryUsage::Default ||
        texture->resource()->GetDesc().Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        upload->buffer_size() != k_bufferSize || texture->buffer_size() != 0)
    {
        return 4;
    }

    const auto sourceBytes = std::as_bytes(std::span{k_source});
    if (!upload->write(0, sourceBytes).has_value() ||
        upload->write(1, sourceBytes).has_value() ||
        gpu->write(0, sourceBytes).has_value() ||
        texture->write(0, sourceBytes).has_value())
    {
        return 5;
    }

    auto queuePoolResult = cue::dx12::DX12QueuePool::create(*device);
    auto commandPoolResult = cue::dx12::DX12CommandPool::create(*device);
    if (!queuePoolResult.has_value() || !commandPoolResult.has_value())
    {
        return 6;
    }
    auto queuePool = queuePoolResult.take_value();
    auto commandPool = commandPoolResult.take_value();
    auto queueResult = queuePool->acquire(cue::QueueType::Graphics);
    auto commandResult = commandPool->acquire(cue::QueueType::Graphics);
    if (!queueResult.has_value() || !commandResult.has_value())
    {
        return 7;
    }
    auto queue = queueResult.take_value();
    auto command = commandResult.take_value();
    auto* native = dynamic_cast<cue::dx12::DX12GpuCommandContext*>(command.get());
    if (!native || !native->command_list())
    {
        return 8;
    }

    // Default Buffer の初期 COMMON State を明示的にコピー先へ遷移させる
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = gpu->resource();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    native->command_list()->ResourceBarrier(1, &barrier);
    native->command_list()->CopyBufferRegion(gpu->resource(), 0, upload->resource(), 0, k_bufferSize);
    // 同じ List で Default Buffer を読み戻すため、コピー元へ遷移させる
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    native->command_list()->ResourceBarrier(1, &barrier);
    native->command_list()->CopyBufferRegion(readback->resource(), 0, gpu->resource(), 0, k_bufferSize);

    if (!command->close().has_value())
    {
        return 9;
    }
    auto completionResult = commandPool->submit(*queue, *command);
    if (!completionResult.has_value())
    {
        return 10;
    }
    auto completion = completionResult.take_value();
    if (!completion->wait().has_value())
    {
        return 11;
    }
    std::array<std::uint32_t, k_source.size()> output{};
    auto outputBytes = std::as_writable_bytes(std::span{output});
    if (!readback->read(0, outputBytes).has_value() || output != k_source ||
        readback->read(1, outputBytes).has_value() || upload->read(0, outputBytes).has_value())
    {
        return 12;
    }

    command.reset();
    queue.reset();
    if (!commandPool->shutdown().has_value() || !queuePool->shutdown().has_value())
    {
        return 13;
    }
    return 0;
}

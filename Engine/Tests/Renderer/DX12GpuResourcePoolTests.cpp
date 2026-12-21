#include <DX12/DX12GpuResourcePool.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>

#include <dxgi.h>

#include <DX12/DX12CommandPool.h>
#include <DX12/DX12GpuResource.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>

namespace
{
/// @brief ResourcePool が Native 診断値を保持して Device Lost を返すか確認する
bool is_device_lost(const cue::Error* a_error)
{
    return a_error && a_error->category == cue::ErrorCategory::PlatformFailure &&
           a_error->operation == "ManualCompletion.device_removed" && a_error->nativeCode == DXGI_ERROR_DEVICE_REMOVED;
}

/// @brief 未完了、完了、Device Lost の状態を切り替える Completion
class ManualCompletion final : public cue::ICommandCompletion
{
  public:
    enum class Status
    {
        Pending,
        Complete,
        DeviceLost,
    };

    /// @brief GPU 完了を模した状態を切り替える
    void complete() noexcept
    {
        set_status(Status::Complete);
    }

    /// @brief WARP Device に影響を与えず完了確認の結果を制御する
    void set_status(Status a_status) noexcept
    {
        m_status.store(a_status);
    }

    /// @brief Test 用 Completion の Queue 種類を返す
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Graphics;
    }

    /// @brief 外部から設定した完了状態を返す
    [[nodiscard]] cue::Result<bool> completion_status() const override
    {
        const auto status = m_status.load();
        if (status == Status::DeviceLost)
        {
            return cue::Result<bool>::failure(
                {cue::ErrorCategory::PlatformFailure, "ManualCompletion.device_removed", DXGI_ERROR_DEVICE_REMOVED});
        }
        return cue::Result<bool>::success(status == Status::Complete);
    }

    /// @brief 未完了なら Test の誤った停止順を失敗として返す
    [[nodiscard]] cue::Result<void> wait() override
    {
        auto status = completion_status();
        if (!status.has_value())
        {
            return cue::Result<void>::failure(*status.try_error());
        }
        if (!*status.try_value())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "ManualCompletion.wait"});
        }
        return cue::Result<void>::success();
    }

  private:
    std::atomic<Status> m_status = Status::Pending;
};

/// @brief 待機の呼出時にだけ GPU 完了を再現し、非待機と安全待機を区別する
class WaitCompletion final : public cue::ICommandCompletion
{
  public:
    /// @brief Test の Queue 種類を返す
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Graphics;
    }

    /// @brief 待機が実際に完了を確認したか返す
    [[nodiscard]] cue::Result<bool> completion_status() const override
    {
        return cue::Result<bool>::success(waitCount != 0);
    }

    /// @brief 未完了状態を一度の待機で正常完了へ変える
    [[nodiscard]] cue::Result<void> wait() override
    {
        ++waitCount;
        return cue::Result<void>::success();
    }

    std::size_t waitCount = 0;
};

/// @brief Default の連続更新と Upload の CPU 上書きが GPU 完了後だけ許可されることを確認する
bool verify_wait_acquire(cue::dx12::DX12GpuResourcePool &a_pool)
{
    for (const auto usage : {cue::GpuMemoryUsage::Default, cue::GpuMemoryUsage::Upload})
    {
        auto handleResult = a_pool.create_buffer({64, usage});
        if (!handleResult.has_value())
        {
            return false;
        }
        const auto handle = handleResult.take_value();
        auto initial = a_pool.can_acquire(handle, cue::GpuResourceAccess::Write);
        if (!initial.has_value() || !*initial.try_value())
        {
            return false;
        }
        auto leaseResult = a_pool.acquire(handle, cue::GpuResourceAccess::Read);
        if (!leaseResult.has_value())
        {
            return false;
        }
        auto lease = leaseResult.take_value();
        auto pending = std::make_shared<WaitCompletion>();
        auto active = a_pool.can_acquire(handle, cue::GpuResourceAccess::Write);
        if (!active.has_value() || *active.try_value() || pending->waitCount != 0)
        {
            return false;
        }
        if (!lease->mark_submitted(pending).has_value() ||
            a_pool.acquire_wait(handle, cue::GpuResourceAccess::Write).has_value() || pending->waitCount != 0)
        {
            return false;
        }
        lease.reset();
        auto readable = a_pool.can_acquire(handle, cue::GpuResourceAccess::Read);
        auto writable = a_pool.can_acquire(handle, cue::GpuResourceAccess::Write);
        if (!readable.has_value() || !*readable.try_value() || !writable.has_value() || *writable.try_value() ||
            pending->waitCount != 0)
        {
            return false;
        }
        if (a_pool.acquire(handle, cue::GpuResourceAccess::Write).has_value() || pending->waitCount != 0)
        {
            return false;
        }
        auto next = a_pool.acquire_wait(handle, cue::GpuResourceAccess::Write);
        if (!next.has_value() || pending->waitCount != 1)
        {
            return false;
        }
        next.take_value().reset();
        auto ready = a_pool.can_acquire(handle, cue::GpuResourceAccess::Write);
        if (!ready.has_value() || !*ready.try_value())
        {
            return false;
        }
        if (!a_pool.retire(handle).has_value() ||
            a_pool.acquire_wait(handle, cue::GpuResourceAccess::Write).has_value())
        {
            return false;
        }
    }
    return true;
}
/// @brief Device Lost を伝播し、正常完了した Slot だけを同じ回収で再利用できることを確認する
bool verify_failed_completion(cue::dx12::DX12RenderDevice& a_device)
{
    auto created = cue::dx12::DX12GpuResourcePool::create(a_device);
    if (!created.has_value())
    {
        return false;
    }
    auto pool = created.take_value();
    auto lost = std::make_shared<ManualCompletion>();
    auto healthy = std::make_shared<ManualCompletion>();
    const bool isVerified = [&]()
    {
        auto failedBuffer = pool->create_buffer({64});
        auto healthyBuffer = pool->create_buffer({64});
        if (!failedBuffer.has_value() || !healthyBuffer.has_value())
        {
            return false;
        }

        const auto failedHandle = failedBuffer.take_value();
        const auto healthyHandle = healthyBuffer.take_value();
        auto failedLease = pool->acquire(failedHandle, cue::GpuResourceAccess::Read);
        auto healthyLease = pool->acquire(healthyHandle, cue::GpuResourceAccess::Read);
        if (!failedLease.has_value() || !healthyLease.has_value() ||
            !(*failedLease.try_value())->mark_submitted(lost).has_value() ||
            !(*healthyLease.try_value())->mark_submitted(healthy).has_value())
        {
            return false;
        }

        // Lease の返却後も失敗した完了点を保持し、借用や退役に元のエラーを返す
        lost->set_status(ManualCompletion::Status::DeviceLost);
        failedLease.take_value().reset();
        healthyLease.take_value().reset();
        auto available = pool->can_acquire(failedHandle, cue::GpuResourceAccess::Read);
        auto acquired = pool->acquire(failedHandle, cue::GpuResourceAccess::Read);
        auto waited = pool->acquire_wait(failedHandle, cue::GpuResourceAccess::Write);
        auto retired = pool->retire(failedHandle);
        if (!is_device_lost(available.try_error()) || !is_device_lost(acquired.try_error()) ||
            !is_device_lost(waited.try_error()) || !is_device_lost(retired.try_error()))
        {
            return false;
        }

        // 未完了は退役を許可する。退役確認に失敗した Handle が有効なままかも調べる
        lost->set_status(ManualCompletion::Status::Pending);
        if (!pool->retire(failedHandle).has_value() || !pool->retire(healthyHandle).has_value())
        {
            return false;
        }
        auto pending = pool->collect();
        if (!pending.has_value() || *pending.try_value() != 0)
        {
            return false;
        }

        healthy->complete();
        lost->set_status(ManualCompletion::Status::DeviceLost);
        auto failed = pool->collect();
        auto reusedHealthy = pool->create_buffer({64});
        if (!is_device_lost(failed.try_error()) || !reusedHealthy.has_value() ||
            reusedHealthy.try_value()->index != healthyHandle.index || lost.use_count() != 2)
        {
            return false;
        }

        // 実 Device の再起動ではなく、Test Token の正常完了を使って回収再試行を確認する
        lost->complete();
        auto collected = pool->collect();
        auto reusedFailed = pool->create_buffer({64});
        if (!collected.has_value() || *collected.try_value() != 1 || !reusedFailed.has_value() ||
            reusedFailed.try_value()->index != failedHandle.index ||
            reusedFailed.try_value()->generation == failedHandle.generation || lost.use_count() != 1)
        {
            return false;
        }

        auto finalLease = pool->acquire(*reusedFailed.try_value(), cue::GpuResourceAccess::Read);
        if (!finalLease.has_value() || !(*finalLease.try_value())->mark_submitted(lost).has_value())
        {
            return false;
        }
        lost->set_status(ManualCompletion::Status::DeviceLost);
        finalLease.take_value().reset();
        auto stopped = pool->shutdown();
        if (!is_device_lost(stopped.try_error()) || lost.use_count() != 2)
        {
            return false;
        }
        lost->complete();
        return pool->shutdown().has_value() && lost.use_count() == 1;
    }();
    // 検証途中で失敗しても Pool の最終破棄を模擬 Token で妨げない
    lost->complete();
    healthy->complete();
    return isVerified;
}
} // namespace

/// @brief 世代付き借用、Device Lost 時の保持、遅延破棄と WARP での実コピーを検証する
int main()
{
    auto deviceResult = cue::dx12::DX12RenderDevice::create(cue::dx12::AdapterSelection::Warp);
    if (!deviceResult.has_value())
    {
        return 1;
    }
    auto device = deviceResult.take_value();
    auto poolResult = cue::dx12::DX12GpuResourcePool::create(*device);
    auto foreignPoolResult = cue::dx12::DX12GpuResourcePool::create(*device);
    if (!poolResult.has_value() || !foreignPoolResult.has_value())
    {
        return 2;
    }
    auto pool = poolResult.take_value();
    auto foreignPool = foreignPoolResult.take_value();

    // 通常の所有・借用経路を一次元と三次元でも維持し、借用中の退役で実体を解放しない
    auto line = pool->create_texture1d({8, 4, cue::GpuTextureFormat::R16Float});
    auto volume = pool->create_texture3d({2, 4, 8, 4, cue::GpuTextureFormat::Rgba16Float});
    if (!line.has_value() || !volume.has_value() || pool->create_texture1d({8, 5}).has_value() ||
        pool->create_texture3d({2, 4, 0}).has_value() || pool->create_texture3d({2, 4, 8, 5}).has_value())
    {
        return 61;
    }
    {
        auto first = pool->acquire(*line.try_value(), cue::GpuResourceAccess::Read);
        auto second = pool->acquire(*volume.try_value(), cue::GpuResourceAccess::Write);
        if (!first.has_value() || !second.has_value() || !pool->retire(*line.try_value()).has_value() ||
            !pool->retire(*volume.try_value()).has_value() ||
            (*first.try_value())->resource()->kind() != cue::GpuResourceKind::Texture1D ||
            (*second.try_value())->resource()->kind() != cue::GpuResourceKind::Texture3D)
        {
            return 62;
        }
    }
    if (!pool->collect().has_value())
    {
        return 63;
    }

    if (!verify_wait_acquire(*pool))
    {
        return 50;
    }
    if (!verify_failed_completion(*device))
    {
        return 51;
    }

    auto sharedResult = pool->create_buffer({64, cue::GpuMemoryUsage::Default});
    if (!sharedResult.has_value())
    {
        return 3;
    }
    const cue::GpuResourceHandle shared = sharedResult.take_value();
    if (!shared.is_valid() || foreignPool->acquire(shared, cue::GpuResourceAccess::Read).has_value())
    {
        return 4;
    }
    auto firstResult = pool->acquire(shared, cue::GpuResourceAccess::Read);
    auto secondResult = pool->acquire(shared, cue::GpuResourceAccess::Read);
    if (!firstResult.has_value() || !secondResult.has_value() ||
        pool->acquire(shared, cue::GpuResourceAccess::Write).has_value())
    {
        return 5;
    }
    auto first = firstResult.take_value();
    auto second = secondResult.take_value();
    auto firstCompletion = std::make_shared<ManualCompletion>();
    auto secondCompletion = std::make_shared<ManualCompletion>();
    if (!first->mark_submitted(firstCompletion).has_value() ||
        !second->mark_submitted(secondCompletion).has_value() ||
        first->mark_submitted(firstCompletion).has_value())
    {
        return 6;
    }
    first.reset();
    second.reset();

    // GPU 上の読み取り同士は並行でき、書き込みは全読み取りの完了を待つ
    auto parallelReadResult = pool->acquire(shared, cue::GpuResourceAccess::Read);
    if (!parallelReadResult.has_value() || pool->acquire(shared, cue::GpuResourceAccess::Write).has_value())
    {
        return 7;
    }
    auto parallelRead = parallelReadResult.take_value();
    parallelRead.reset();
    if (!pool->retire(shared).has_value() || pool->acquire(shared, cue::GpuResourceAccess::Read).has_value() ||
        pool->retire(shared).has_value())
    {
        return 8;
    }
    auto firstCollect = pool->collect();
    if (!firstCollect.has_value() || *firstCollect.try_value() != 0)
    {
        return 8;
    }
    firstCompletion->complete();
    auto secondCollect = pool->collect();
    if (!secondCollect.has_value() || *secondCollect.try_value() != 0)
    {
        return 9;
    }
    secondCompletion->complete();
    auto finalCollect = pool->collect();
    if (!finalCollect.has_value() || *finalCollect.try_value() != 1)
    {
        return 10;
    }
    auto reusedResult = pool->create_buffer({64, cue::GpuMemoryUsage::Default});
    if (!reusedResult.has_value())
    {
        return 11;
    }
    const cue::GpuResourceHandle reused = reusedResult.take_value();
    if (reused.index != shared.index || reused.generation == shared.generation ||
        pool->acquire(shared, cue::GpuResourceAccess::Read).has_value())
    {
        return 12;
    }
    auto writerResult = pool->acquire(reused, cue::GpuResourceAccess::Write);
    if (!writerResult.has_value() || pool->acquire(reused, cue::GpuResourceAccess::Read).has_value())
    {
        return 13;
    }
    auto writer = writerResult.take_value();
    auto* persistentNative = dynamic_cast<cue::dx12::DX12GpuResource*>(writer->resource());
    if (!persistentNative || persistentNative->is_placed())
    {
        return 49;
    }
    auto writerCompletion = std::make_shared<ManualCompletion>();
    if (!writer->mark_submitted(writerCompletion).has_value())
    {
        return 14;
    }
    writer.reset();
    if (pool->acquire(reused, cue::GpuResourceAccess::Read).has_value())
    {
        return 15;
    }
    writerCompletion->complete();
    auto afterWriteResult = pool->acquire(reused, cue::GpuResourceAccess::Read);
    if (!afterWriteResult.has_value())
    {
        return 16;
    }
    auto afterWrite = afterWriteResult.take_value();
    afterWrite.reset();
    if (!pool->retire(reused).has_value())
    {
        return 17;
    }

    // 未完了の Placed Resource の領域を先に再利用させない
    auto pendingHandleResult = pool->create_transient_buffer({64, cue::GpuMemoryUsage::Default});
    if (!pendingHandleResult.has_value() ||
        pool->create_transient_buffer({64, cue::GpuMemoryUsage::Upload}).has_value())
    {
        return 36;
    }
    const auto pendingHandle = pendingHandleResult.take_value();
    auto pendingLeaseResult = pool->acquire(pendingHandle, cue::GpuResourceAccess::Read);
    if (!pendingLeaseResult.has_value())
    {
        return 37;
    }
    auto pendingLease = pendingLeaseResult.take_value();
    auto* pendingNative = dynamic_cast<cue::dx12::DX12GpuResource*>(pendingLease->resource());
    if (!pendingNative || !pendingNative->is_placed())
    {
        return 38;
    }
    ID3D12Heap* pendingHeap = pendingNative->placement_heap();
    const std::uint64_t pendingOffset = pendingNative->placement_offset();
    auto pendingCompletion = std::make_shared<ManualCompletion>();
    if (!pendingLease->mark_submitted(pendingCompletion).has_value())
    {
        return 39;
    }
    pendingLease.reset();
    if (!pool->retire(pendingHandle).has_value())
    {
        return 40;
    }
    auto occupiedHandleResult = pool->create_transient_buffer({64, cue::GpuMemoryUsage::Default});
    if (!occupiedHandleResult.has_value())
    {
        return 41;
    }
    const auto occupiedHandle = occupiedHandleResult.take_value();
    auto occupiedLeaseResult = pool->acquire(occupiedHandle, cue::GpuResourceAccess::Read);
    if (!occupiedLeaseResult.has_value())
    {
        return 42;
    }
    auto occupiedLease = occupiedLeaseResult.take_value();
    auto* occupiedNative = dynamic_cast<cue::dx12::DX12GpuResource*>(occupiedLease->resource());
    if (!occupiedNative || (occupiedNative->placement_heap() == pendingHeap &&
                            occupiedNative->placement_offset() == pendingOffset))
    {
        return 43;
    }
    occupiedLease.reset();
    pendingCompletion->complete();
    auto pendingCollect = pool->collect();
    if (!pendingCollect.has_value() || *pendingCollect.try_value() != 1)
    {
        return 44;
    }
    auto reusedPlacedResult = pool->create_transient_buffer({64, cue::GpuMemoryUsage::Default});
    if (!reusedPlacedResult.has_value())
    {
        return 45;
    }
    const auto reusedPlacedHandle = reusedPlacedResult.take_value();
    auto reusedPlacedLeaseResult = pool->acquire(reusedPlacedHandle, cue::GpuResourceAccess::Read);
    if (!reusedPlacedLeaseResult.has_value())
    {
        return 46;
    }
    auto reusedPlacedLease = reusedPlacedLeaseResult.take_value();
    auto* reusedPlacedNative = dynamic_cast<cue::dx12::DX12GpuResource*>(reusedPlacedLease->resource());
    if (!reusedPlacedNative || reusedPlacedNative->placement_heap() != pendingHeap ||
        reusedPlacedNative->placement_offset() != pendingOffset)
    {
        return 47;
    }
    reusedPlacedLease.reset();
    if (!pool->retire(occupiedHandle).has_value() || !pool->retire(reusedPlacedHandle).has_value())
    {
        return 48;
    }

    constexpr std::array<std::uint32_t, 4> k_source = {0x12345678, 0x9abcdef0, 0x13572468, 0xdeadbeef};
    constexpr std::uint64_t k_size = sizeof(k_source);
    auto uploadHandleResult = pool->create_buffer({k_size, cue::GpuMemoryUsage::Upload});
    auto gpuHandleResult = pool->create_transient_buffer({k_size, cue::GpuMemoryUsage::Default});
    auto readbackHandleResult = pool->create_buffer({k_size, cue::GpuMemoryUsage::Readback});
    auto textureHandleResult = pool->create_transient_texture2d({4, 4});
    if (!uploadHandleResult.has_value() || !gpuHandleResult.has_value() ||
        !readbackHandleResult.has_value() || !textureHandleResult.has_value())
    {
        return 18;
    }
    const auto uploadHandle = uploadHandleResult.take_value();
    const auto gpuHandle = gpuHandleResult.take_value();
    const auto readbackHandle = readbackHandleResult.take_value();
    const auto textureHandle = textureHandleResult.take_value();
    auto uploadResult = pool->acquire(uploadHandle, cue::GpuResourceAccess::Write);
    auto gpuResult = pool->acquire(gpuHandle, cue::GpuResourceAccess::Write);
    auto readbackResult = pool->acquire(readbackHandle, cue::GpuResourceAccess::Write);
    if (!uploadResult.has_value() || !gpuResult.has_value() || !readbackResult.has_value())
    {
        return 19;
    }
    auto upload = uploadResult.take_value();
    auto gpu = gpuResult.take_value();
    auto readback = readbackResult.take_value();
    auto* uploadNative = dynamic_cast<cue::dx12::DX12GpuResource*>(upload->resource());
    auto* gpuNative = dynamic_cast<cue::dx12::DX12GpuResource*>(gpu->resource());
    auto* readbackNative = dynamic_cast<cue::dx12::DX12GpuResource*>(readback->resource());
    if (!uploadNative || !gpuNative || !readbackNative || !gpuNative->is_placed() ||
        uploadNative->is_placed() || readbackNative->is_placed() ||
        !uploadNative->write(0, std::as_bytes(std::span{k_source})).has_value())
    {
        return 20;
    }
    auto queuePoolResult = cue::dx12::DX12QueuePool::create(*device);
    auto commandPoolResult = cue::dx12::DX12CommandPool::create(*device);
    if (!queuePoolResult.has_value() || !commandPoolResult.has_value())
    {
        return 21;
    }
    auto queuePool = queuePoolResult.take_value();
    auto commandPool = commandPoolResult.take_value();
    auto queueResult = queuePool->acquire(cue::QueueType::Graphics);
    auto commandResult = commandPool->acquire(cue::QueueType::Graphics);
    if (!queueResult.has_value() || !commandResult.has_value())
    {
        return 22;
    }
    auto queue = queueResult.take_value();
    auto command = commandResult.take_value();
    auto* nativeCommand = dynamic_cast<cue::dx12::DX12GpuCommandContext*>(command.get());
    if (!nativeCommand || !nativeCommand->command_list())
    {
        return 23;
    }
    // Placed Buffer の初回使用前に simple model の Activation Barrier を記録する
    D3D12_RESOURCE_BARRIER activation{};
    activation.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    activation.Aliasing.pResourceAfter = gpuNative->resource();
    nativeCommand->command_list()->ResourceBarrier(1, &activation);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = gpuNative->resource();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    nativeCommand->command_list()->ResourceBarrier(1, &barrier);
    nativeCommand->command_list()->CopyBufferRegion(gpuNative->resource(), 0, uploadNative->resource(), 0, k_size);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    nativeCommand->command_list()->ResourceBarrier(1, &barrier);
    nativeCommand->command_list()->CopyBufferRegion(readbackNative->resource(), 0, gpuNative->resource(), 0, k_size);
    if (!command->close().has_value())
    {
        return 24;
    }
    auto submittedResult = commandPool->submit(*queue, *command);
    if (!submittedResult.has_value())
    {
        return 25;
    }
    std::shared_ptr<cue::ICommandCompletion> completion(submittedResult.take_value());
    if (!upload->mark_submitted(completion).has_value() || !gpu->mark_submitted(completion).has_value() ||
        !readback->mark_submitted(completion).has_value())
    {
        return 26;
    }
    upload.reset();
    gpu.reset();
    readback.reset();
    if (!pool->retire(uploadHandle).has_value() || !pool->retire(gpuHandle).has_value())
    {
        return 27;
    }
    if (!completion->wait().has_value())
    {
        return 28;
    }
    auto outputResult = pool->acquire(readbackHandle, cue::GpuResourceAccess::Read);
    if (!outputResult.has_value())
    {
        return 29;
    }
    auto output = outputResult.take_value();
    auto* outputNative = dynamic_cast<cue::dx12::DX12GpuResource*>(output->resource());
    std::array<std::uint32_t, k_source.size()> copied{};
    if (!outputNative || !outputNative->read(0, std::as_writable_bytes(std::span{copied})).has_value() ||
        copied != k_source)
    {
        return 30;
    }
    output.reset();
    if (!pool->retire(readbackHandle).has_value() || !pool->retire(textureHandle).has_value())
    {
        return 31;
    }
    command.reset();
    queue.reset();
    // 破棄予約後も Lease を保持すれば Pool 停止は失敗し、Resource は借用側で生存する
    auto activeHandleResult = pool->create_buffer({32, cue::GpuMemoryUsage::Default});
    if (!activeHandleResult.has_value())
    {
        return 32;
    }
    const auto activeHandle = activeHandleResult.take_value();
    auto activeResult = pool->acquire(activeHandle, cue::GpuResourceAccess::Read);
    if (!activeResult.has_value())
    {
        return 33;
    }
    auto active = activeResult.take_value();
    auto activeCompletion = std::make_shared<ManualCompletion>();
    if (!pool->retire(activeHandle).has_value() ||
        !active->mark_submitted(activeCompletion).has_value() ||
        pool->shutdown().has_value() || active->resource() == nullptr)
    {
        return 34;
    }
    activeCompletion->complete();
    active.reset();
    if (!pool->shutdown().has_value() || !commandPool->shutdown().has_value() ||
        !queuePool->shutdown().has_value() || pool->create_buffer({64}).has_value() ||
        pool->acquire(readbackHandle, cue::GpuResourceAccess::Read).has_value() ||
        !pool->shutdown().has_value())
    {
        return 35;
    }
    return 0;
}

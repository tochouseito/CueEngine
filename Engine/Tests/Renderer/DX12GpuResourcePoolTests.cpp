#include <DX12/DX12GpuResourcePool.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <d3d12sdklayers.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <DX12/DX12Backend.h>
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

/// @brief Device Lost を未完了や完了として扱わず、最後の読み取りが終わるまで Slot を保持する
bool test_view_completions(cue::dx12::DX12GpuResourcePool &a_pool, cue::GpuViewHandle a_view)
{
    const auto first = std::make_shared<ManualCompletion>();
    const auto last = std::make_shared<ManualCompletion>();
    const auto verified = [&]
    {
        {
            auto a = a_pool.acquire(a_view.resource, cue::GpuResourceAccess::Read);
            auto b = a_pool.acquire(a_view.resource, cue::GpuResourceAccess::Read);
            if (!a.has_value() || !b.has_value() || !a_pool.borrow_view(**a.try_value(), a_view).has_value() ||
                !a_pool.borrow_view(**b.try_value(), a_view).has_value() ||
                !(*a.try_value())->mark_submitted(first).has_value() ||
                !(*b.try_value())->mark_submitted(last).has_value())
            {
                return false;
            }
        }
        first->complete();
        auto busy = a_pool.release_view(a_view);
        last->set_status(ManualCompletion::Status::DeviceLost);
        auto lost = a_pool.release_view(a_view);
        return !busy.has_value() && busy.try_error()->category == cue::ErrorCategory::InvalidState &&
               is_device_lost(lost.try_error()) && !a_pool.retire(a_view.resource).has_value();
    }();
    first->complete();
    last->complete();
    return verified && a_pool.release_view(a_view).has_value();
}

/// @brief 同名の複数枠が独立し、返却拒否時だけ登録が残ることを検証する
int test_frame_names(cue::IGpuResourcePool &a_pool)
{
    using namespace cue;
    auto a = a_pool.create_buffer({256, GpuMemoryUsage::Upload});
    auto b = a_pool.create_buffer({256, GpuMemoryUsage::Upload});
    if (!a.has_value() || !b.has_value())
    {
        return __LINE__;
    }
    const auto first = a.take_value();
    const auto second = b.take_value();
    const GpuBufferViewDesc desc{GpuViewType::ConstantBuffer, GpuBufferViewFormat::Constant, 0, 256};
    auto cbv0 = a_pool.create_buffer_view(first, desc);
    auto cbv1 = a_pool.create_buffer_view(second, desc);
    if (!cbv0.has_value() || !cbv1.has_value())
    {
        return __LINE__;
    }
    const auto view0 = cbv0.take_value();
    const auto view1 = cbv1.take_value();
    auto foreign = first;
    ++foreign.poolId;
    auto wrong = view0;
    wrong.type = GpuViewType::ShaderResource;
    std::string name = "Camera";
    if (a_pool.register_resource_name(foreign, name).has_value() ||
        a_pool.register_resource_name(first, "").has_value() ||
        a_pool.register_view_name(view0, std::string_view{"A\0B", 3}).has_value() ||
        a_pool.register_view_name(wrong, name).has_value() ||
        !a_pool.register_resource_name(first, name).has_value() ||
        !a_pool.register_view_name(view0, name).has_value() ||
        a_pool.register_resource_name(first, "Duplicate").has_value() ||
        a_pool.register_resource_name(second, name).has_value() || a_pool.register_view_name(view1, name).has_value() ||
        !a_pool.register_resource_name(second, name, 1).has_value() ||
        !a_pool.register_view_name(view1, name, 1).has_value())
    {
        return __LINE__;
    }
    // 登録元の文字列を変更しても検索結果は変わらない
    name[0] = 'X';
    auto found = a_pool.find_resource("Camera");
    auto foundView = a_pool.find_view("Camera");
    if (!found.has_value() || found.try_value()->index != first.index ||
        !foundView.has_value() || foundView.try_value()->viewId != view0.viewId ||
        a_pool.find_resource("Camera", 2).has_value() || a_pool.find_view("Camera", 2).has_value())
    {
        return __LINE__;
    }

    const auto fence = std::make_shared<ManualCompletion>();
    {
        auto reader = a_pool.acquire(found.take_value(), GpuResourceAccess::Read);
        if (!reader.has_value() || !(*reader.try_value())->mark_submitted(fence).has_value())
        {
            return __LINE__;
        }
    }
    // 一方の枠が未完了でも別枠は書き込み可能。失敗した返却で名前を除去しない
    auto next = a_pool.find_resource("Camera", 1);
    auto nextView = a_pool.find_view("Camera", 1);
    const bool independent = next.has_value() && next.try_value()->index == second.index &&
                             nextView.has_value() && nextView.try_value()->viewId == view1.viewId &&
                             a_pool.acquire(next.take_value(), GpuResourceAccess::Write).has_value() &&
                             !a_pool.release_view(view0).has_value() && !a_pool.retire(first).has_value() &&
                             a_pool.find_view("Camera").has_value() && a_pool.find_resource("Camera").has_value();
    fence->set_status(ManualCompletion::Status::DeviceLost);
    auto lost = a_pool.release_view(view0);
    const bool retained = is_device_lost(lost.try_error()) && a_pool.find_view("Camera").has_value();
    fence->complete();
    if (!independent || !retained || !a_pool.release_view(view0).has_value() ||
        a_pool.find_view("Camera").has_value() || a_pool.register_view_name(view0, "Camera").has_value() ||
        !a_pool.retire(first).has_value() || a_pool.find_resource("Camera").has_value() ||
        a_pool.register_resource_name(first, "Camera").has_value())
    {
        return __LINE__;
    }

    // 同じ名前と枠を Texture に使い直しても古い Buffer の世代は復活しない
    GpuTexture2DDesc desc2d{4, 4};
    desc2d.isShaderReadable = true;
    auto texture = a_pool.create_texture2d(desc2d);
    if (!texture.has_value() || texture.try_value()->index != first.index ||
        texture.try_value()->generation == first.generation ||
        a_pool.acquire(first, GpuResourceAccess::Read).has_value())
    {
        return __LINE__;
    }
    const auto image = texture.take_value();
    auto srv = a_pool.create_texture_view(image, GpuViewType::ShaderResource);
    if (!srv.has_value() || !a_pool.register_resource_name(image, "Camera").has_value() ||
        !a_pool.register_view_name(*srv.try_value(), "Camera").has_value() ||
        !a_pool.find_view("Camera", 1).has_value() || !a_pool.release_view(srv.take_value()).has_value() ||
        !a_pool.retire(image).has_value() || !a_pool.release_view(view1).has_value())
    {
        return __LINE__;
    }
    // 退役済みの枠は GPU 完了前に再登録できる。旧世代の実体だけは完了まで保持する
    const auto pending = std::make_shared<ManualCompletion>();
    {
        auto lease = a_pool.acquire(second, GpuResourceAccess::Read);
        if (!lease.has_value() || !(*lease.try_value())->mark_submitted(pending).has_value())
        {
            return __LINE__;
        }
    }
    auto replacement = a_pool.create_buffer({256});
    const bool replaced = replacement.has_value() && a_pool.retire(second).has_value() &&
                          !a_pool.find_resource("Camera", 1).has_value() &&
                          a_pool.register_resource_name(*replacement.try_value(), "Camera", 1).has_value();
    auto before = a_pool.collect();
    pending->complete();
    auto after = a_pool.collect();
    auto current = a_pool.find_resource("Camera", 1);
    if (!replaced || !before.has_value() || before.take_value() != 0 || !after.has_value() || after.take_value() != 1 ||
        !current.has_value() || current.try_value()->index != replacement.try_value()->index ||
        !a_pool.retire(current.take_value()).has_value())
    {
        return __LINE__;
    }
    return 0;
}

/// @brief Write Lease で取得した対を使い、Buffer と Texture の Clear 結果を全要素読み戻す
int test_uav_clear(cue::dx12::DX12Backend &a_backend, cue::dx12::DX12GpuResourcePool &a_pool, bool a_isTexture)
{
    using namespace cue;
    using namespace cue::dx12;
    constexpr std::uint32_t k_width = 4;
    constexpr std::uint32_t k_height = 4;
    constexpr auto k_rowBytes = k_width * sizeof(std::uint32_t);
    constexpr auto k_pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr auto k_uint = 0x1234abcdu;
    constexpr float k_float = 0.625f;
    constexpr GpuBufferViewDesc k_uav{GpuViewType::UnorderedAccess, GpuBufferViewFormat::R32Uint, 0,
                                      k_rowBytes * k_height};
    // Texture は先頭以外の Mip を選び、CPU と GPU の両 Descriptor が同じ範囲を指すことも確認する
    GpuTexture2DDesc desc{2 * k_width, 2 * k_height, 2, GpuTextureFormat::R32Float};
    desc.isUnorderedAccess = true;
    auto resource = a_isTexture ? a_pool.create_texture2d(desc)
                                : a_pool.create_buffer({k_uav.byteSize, GpuMemoryUsage::Default, true});
    auto readback = a_pool.create_buffer({k_pitch * k_height, GpuMemoryUsage::Readback});
    if (!resource.has_value() || !readback.has_value())
    {
        return __LINE__;
    }
    const auto handle = resource.take_value();
    const auto destination = readback.take_value();
    auto created = a_isTexture ? a_pool.create_texture_view(handle, GpuViewType::UnorderedAccess, {1, 1})
                               : a_pool.create_buffer_view(handle, k_uav);
    if (!created.has_value())
    {
        return __LINE__;
    }
    const auto view = created.take_value();
    if (!a_isTexture)
    {
        // 提出済みの UAV は完了まで CPU 側も返却しない
        const auto fence = std::make_shared<ManualCompletion>();
        {
            auto lease = a_pool.acquire(handle, GpuResourceAccess::Write);
            if (!lease.has_value() || !(*lease.try_value())->mark_submitted(fence).has_value())
            {
                return __LINE__;
            }
        }
        const bool retained = !a_pool.release_view(view).has_value() &&
                              !a_pool.create_buffer_view(handle, k_uav).has_value();
        fence->complete();
        if (!retained)
        {
            return __LINE__;
        }
        // 非可視 Heap が満杯になっても可視 Heap のもう一枠を消費しない
        if (a_pool.create_buffer_view(handle, k_uav).has_value())
        {
            return __LINE__;
        }
        auto srv = a_pool.create_buffer_view(handle, {GpuViewType::ShaderResource, GpuBufferViewFormat::R32Uint,
                                                      0, k_uav.byteSize});
        if (!srv.has_value() || !a_pool.release_view(srv.take_value()).has_value())
        {
            return __LINE__;
        }
    }

    const auto type = a_isTexture ? QueueType::Compute : QueueType::Graphics;
    auto queue = a_backend.get_queue_pool()->acquire(type);
    auto command = a_backend.get_command_pool()->acquire(type);
    auto copy = a_backend.get_command_pool()->acquire(QueueType::Copy);
    auto source = a_pool.acquire(handle, GpuResourceAccess::Write);
    auto target = a_pool.acquire(destination, GpuResourceAccess::Write);
    if (!queue.has_value() || !command.has_value() || !copy.has_value() || !source.has_value() || !target.has_value())
    {
        return __LINE__;
    }
    auto writer = source.take_value();
    auto receiver = target.take_value();
    auto *context = dynamic_cast<DX12GpuCommandContext *>(command.try_value()->get());
    auto *copyContext = dynamic_cast<DX12GpuCommandContext *>(copy.try_value()->get());
    auto *output = static_cast<DX12GpuResource *>(receiver->resource());
    auto *input = static_cast<DX12GpuResource *>(writer->resource())->resource();
    auto pair = a_pool.borrow_view(*writer, view);
    auto *cpu = a_backend.get_descriptor_allocator(DX12DescriptorHeapRole::CpuView);
    auto *shader = a_backend.get_descriptor_allocator(DX12DescriptorHeapRole::ShaderView);
    if (!context || !copyContext || !pair.has_value() || !cpu || !shader ||
        pair.try_value()->cpu.ptr != cpu->heap()->GetCPUDescriptorHandleForHeapStart().ptr ||
        pair.try_value()->heap != shader->heap() || !pair.try_value()->gpu.ptr ||
        copyContext->clear_uav_uint(a_pool, *writer, view, {}).has_value() ||
        copyContext->clear_uav_float(a_pool, *writer, view, {}).has_value() ||
        context->clear_uav_uint(a_pool, *receiver, view, {}).has_value())
    {
        return __LINE__;
    }
    if (a_isTexture)
    {
        if (context->clear_uav_uint(a_pool, *writer, view, {}).has_value() ||
            !context->clear_uav_float(a_pool, *writer, view, {k_float}).has_value())
        {
            return __LINE__;
        }
    }
    else if (context->clear_uav_float(a_pool, *writer, view, {}).has_value() ||
             !context->clear_uav_uint(a_pool, *writer, view, {k_uint}).has_value())
    {
        return __LINE__;
    }
    // Clear から COMMON に戻ったことを前提に Copy を記録する
    auto *list = context->command_list();
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {input, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    if (a_isTexture)
    {
        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = input;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.SubresourceIndex = 1;
        D3D12_TEXTURE_COPY_LOCATION to{};
        to.pResource = output->resource();
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, k_width, k_height, 1, k_pitch};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    else
    {
        list->CopyBufferRegion(output->resource(), 0, input, 0, k_uav.byteSize);
    }
    if (!context->close().has_value() || context->clear_uav_float(a_pool, *writer, view, {}).has_value() ||
        context->clear_uav_uint(a_pool, *writer, view, {}).has_value())
    {
        return __LINE__;
    }
    auto submitted = a_backend.get_command_pool()->submit(**queue.try_value(), *context);
    if (!submitted.has_value())
    {
        return __LINE__;
    }
    std::shared_ptr<ICommandCompletion> completion(submitted.take_value());
    const bool isTracked = writer->mark_submitted(completion).has_value() &&
                           receiver->mark_submitted(completion).has_value();
    if (!completion->wait().has_value() || !isTracked || a_pool.borrow_view(*writer, view).has_value())
    {
        return __LINE__;
    }
    writer.reset();
    receiver.reset();
    auto result = a_pool.acquire(destination, GpuResourceAccess::Read);
    if (!result.has_value() || !a_pool.release_view(view).has_value())
    {
        return __LINE__;
    }
    auto reader = result.take_value();
    auto *data = static_cast<DX12GpuResource *>(reader->resource());
    for (std::uint32_t y = 0; y < k_height; ++y)
    {
        std::array<std::uint32_t, k_width> row{};
        if (!data->read(y * (a_isTexture ? k_pitch : k_rowBytes), std::as_writable_bytes(std::span{row})).has_value())
        {
            return __LINE__;
        }
        for (const auto value : row)
        {
            if (value != (a_isTexture ? std::bit_cast<std::uint32_t>(k_float) : k_uint))
            {
                return __LINE__;
            }
        }
    }
    reader.reset();
    return a_pool.retire(handle).has_value() && a_pool.retire(destination).has_value() ? 0 : __LINE__;
}

/// @brief 可視 Heap と非可視 Heap の容量を分けて名前登録と UAV の再利用を検証する
int test_named_views_and_clear(cue::dx12::AdapterSelection a_selection)
{
    using namespace cue::dx12;
    DX12DescriptorHeapConfig config;
    config.shaderViewCapacity = 2;
    config.cpuViewCapacity = 1;
    auto created = DX12Backend::create(a_selection, config);
    if (!created.has_value())
    {
        return __LINE__;
    }
    auto backend = created.take_value();
    auto *pool = dynamic_cast<DX12GpuResourcePool *>(backend->get_resource_pool());
    if (!pool)
    {
        return __LINE__;
    }
    auto *device = static_cast<DX12RenderDevice *>(backend->get_render_device());
    Microsoft::WRL::ComPtr<ID3D12InfoQueue> diagnostics;
    if (SUCCEEDED(device->device()->QueryInterface(IID_PPV_ARGS(&diagnostics))))
    {
        diagnostics->ClearStoredMessages();
    }
    if (const int result = test_frame_names(*pool))
    {
        return result;
    }
    if (const int result = test_uav_clear(*backend, *pool, false))
    {
        return result;
    }
    if (const int result = test_uav_clear(*backend, *pool, true))
    {
        return result;
    }
    // Readback が成功しても Descriptor や State の違反は見逃さない
    if (diagnostics)
    {
        const auto count = diagnostics->GetNumStoredMessages();
        for (UINT64 index = 0; index < count; ++index)
        {
            SIZE_T size = 0;
            if (FAILED(diagnostics->GetMessage(index, nullptr, &size)))
            {
                return __LINE__;
            }
            std::vector<std::max_align_t> storage((size + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
            auto *message = reinterpret_cast<D3D12_MESSAGE *>(storage.data());
            if (FAILED(diagnostics->GetMessage(index, message, &size)))
            {
                return __LINE__;
            }
            if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                message->Severity == D3D12_MESSAGE_SEVERITY_ERROR)
            {
                std::fprintf(stderr, "UAV validation: %s\n", message->pDescription);
                return __LINE__;
            }
        }
        std::printf("D3D12 InfoQueue: no error or corruption (%llu messages)\n", count);
        diagnostics.Reset();
    }
    return backend->shutdown().has_value() ? 0 : __LINE__;
}

/// @brief 容量 1 の Heap で世代、所有者、種別、破棄順と失敗時の Slot 非消費を検証する
int test_pooled_views()
{
    using namespace cue;
    using namespace cue::dx12;
    DX12DescriptorHeapConfig config;
    config.shaderViewCapacity = 1;
    config.rtvCapacity = 1;
    config.dsvCapacity = 1;
    auto created = DX12Backend::create(AdapterSelection::Warp, config);
    if (!created.has_value())
    {
        return __LINE__;
    }
    auto backend = created.take_value();
    auto *pool = dynamic_cast<DX12GpuResourcePool *>(backend->get_resource_pool());
    if (!pool)
    {
        return __LINE__;
    }
    IGpuResourcePool &resources = *pool;
    auto buffer = resources.create_buffer({131072, GpuMemoryUsage::Default, true});
    auto plain = resources.create_buffer({512});
    auto readback = resources.create_buffer({512, GpuMemoryUsage::Readback});
    GpuTexture2DDesc color{16, 16, 2, GpuTextureFormat::Rgba8Unorm, true, true};
    color.isUnorderedAccess = true;
    auto texture = resources.create_texture2d(color);
    GpuTexture2DDesc depth{16, 16, 1, GpuTextureFormat::D32Float};
    depth.isDepthStencil = true;
    auto depthTexture = resources.create_texture2d(depth);
    if (!buffer.has_value() || !plain.has_value() || !readback.has_value() || !texture.has_value() ||
        !depthTexture.has_value())
    {
        return __LINE__;
    }
    const auto owner = buffer.take_value();
    const auto other = plain.take_value();
    const auto image = texture.take_value();
    using type = GpuViewType;
    using format = GpuBufferViewFormat;
    // 物理配置に依存せず、同じ領域を共有する Texture でも各 Resource の読み取り許可を守る
    GpuTexture2DDesc denied{8, 8};
    auto allowed = denied;
    allowed.isShaderReadable = true;
    auto committed = resources.create_texture2d(denied);
    auto placed = resources.create_transient_texture2d(denied);
    const std::array aliases{denied, allowed};
    auto shared = resources.create_alias_texture2ds(aliases);
    if (!committed.has_value() || !placed.has_value() || !shared.has_value() || shared.try_value()->size() != 2 ||
        resources.create_texture_view(*committed.try_value(), type::ShaderResource).has_value() ||
        resources.create_texture_view(*placed.try_value(), type::ShaderResource).has_value() ||
        resources.create_texture_view(shared.try_value()->front(), type::ShaderResource).has_value())
    {
        return __LINE__;
    }
    auto allowedView = resources.create_texture_view(shared.try_value()->back(), type::ShaderResource);
    if (!allowedView.has_value() || !resources.release_view(allowedView.take_value()).has_value())
    {
        return __LINE__;
    }
    constexpr GpuBufferViewDesc cbv{type::ConstantBuffer, format::Constant, 256, 65536};
    constexpr GpuBufferViewDesc uav{type::UnorderedAccess, format::R32Uint, 0, 4};
    constexpr GpuBufferViewDesc invalid[] = {
        {type::ConstantBuffer, format::Constant, 4, 256},
        {type::ConstantBuffer, format::Constant, 0, 255},
        {type::ConstantBuffer, format::Constant, 0, 65536 + 256},
        {type::ConstantBuffer, format::R32Float, 0, 256},
        {type::ShaderResource, format::Constant, 0, 256},
        {type::ShaderResource, format::Raw, 4, 16},
        {type::ShaderResource, format::Raw, 0, 0},
        {type::ShaderResource, format::R32Float, 0, 7},
        {type::ShaderResource, format::R32Float, 0, 4, 4},
        {type::ShaderResource, format::Structured, 0, 16, 0},
        {type::UnorderedAccess, format::Structured, 0, 18, 6},
        {type::UnorderedAccess, format::Structured, 0, 4096, 4096},
        {type::UnorderedAccess, format::Structured, 4, 16, 8},
        {type::UnorderedAccess, format::R32Uint, 131072, 4},
        {type::UnorderedAccess, format::Raw, (std::numeric_limits<std::uint64_t>::max)() - 15, 32},
        {type::RenderTarget, format::Raw, 0, 16},
        {type::ShaderResource, static_cast<format>(255), 0, 16},
    };
    for (const auto &desc : invalid)
    {
        if (resources.create_buffer_view(owner, desc).has_value())
        {
            return __LINE__;
        }
    }
    auto foreign = owner;
    ++foreign.poolId;
    if (resources.create_buffer_view(foreign, cbv).has_value() ||
        resources.create_buffer_view(other, uav).has_value() ||
        resources.create_buffer_view(*readback.try_value(), {type::ShaderResource, format::Raw, 0, 16}).has_value() ||
        resources.create_buffer_view(image, cbv).has_value() ||
        resources.create_texture_view(owner, type::ShaderResource).has_value() ||
        resources.create_texture_view(image, type::ConstantBuffer).has_value() ||
        resources.create_texture_view(image, type::ShaderResource, {2, 1}).has_value() ||
        resources.release_view({}).has_value())
    {
        return __LINE__;
    }
    auto constant = resources.create_buffer_view(owner, cbv);
    if (!constant.has_value() || resources.create_buffer_view(owner, uav).has_value() ||
        resources.create_texture_view(image, type::ShaderResource).has_value() || resources.retire(owner).has_value())
    {
        return __LINE__;
    }
    const auto old = constant.take_value();
    auto wrongOwner = old;
    wrongOwner.resource = other;
    auto wrongKind = old;
    wrongKind.type = type::UnorderedAccess;
    if (resources.release_view(wrongOwner).has_value() || resources.release_view(wrongKind).has_value() ||
        !test_view_completions(*pool, old))
    {
        return __LINE__;
    }
    // 同じ Slot と同じ用途で再生成しても前の Handle は復活しない
    auto replacement = resources.create_buffer_view(owner, cbv);
    if (!replacement.has_value() || resources.release_view(old).has_value() ||
        !resources.release_view(replacement.take_value()).has_value())
    {
        return __LINE__;
    }
    auto output = resources.create_buffer_view(owner, uav);
    if (!output.has_value())
    {
        return __LINE__;
    }
    {
        auto reader = resources.acquire(owner, GpuResourceAccess::Read);
        auto unrelated = resources.acquire(other, GpuResourceAccess::Write);
        if (!reader.has_value() || !unrelated.has_value() ||
            pool->borrow_view(**reader.try_value(), *output.try_value()).has_value() ||
            pool->borrow_view(**unrelated.try_value(), *output.try_value()).has_value() ||
            resources.release_view(*output.try_value()).has_value())
        {
            return __LINE__;
        }
    }
    if (!resources.release_view(output.take_value()).has_value() || !resources.retire(owner).has_value())
    {
        return __LINE__;
    }
    auto reused = resources.create_buffer({131072});
    if (!reused.has_value() || reused.try_value()->index != owner.index ||
        resources.create_buffer_view(owner, cbv).has_value())
    {
        return __LINE__;
    }
    // RTV / DSV は別 Heap、SRV / UAV は直前の Buffer と同じ Heap を使う
    for (const auto kind : {type::RenderTarget, type::DepthStencil, type::ShaderResource, type::UnorderedAccess})
    {
        const auto resource = kind == type::DepthStencil ? *depthTexture.try_value() : image;
        auto view = resources.create_texture_view(resource, kind);
        if (!view.has_value() || resources.retire(resource).has_value())
        {
            return __LINE__;
        }
        {
            auto writer = resources.acquire(resource, GpuResourceAccess::Write);
            if (!writer.has_value())
            {
                return __LINE__;
            }
            auto binding = pool->borrow_view(**writer.try_value(), *view.try_value());
            const bool visible = kind == type::ShaderResource || kind == type::UnorderedAccess;
            if (!binding.has_value() || !binding.try_value()->cpu.ptr ||
                (binding.try_value()->gpu.ptr != 0) != visible || (binding.try_value()->heap != nullptr) != visible ||
                resources.release_view(*view.try_value()).has_value())
            {
                return __LINE__;
            }
        }
        if (!resources.release_view(view.take_value()).has_value())
        {
            return __LINE__;
        }
    }
    // 通常停止でも明示返却していない View を Resource より先に解放する
    return resources.create_buffer_view(*reused.try_value(), cbv).has_value() && backend->shutdown().has_value()
               ? 0
               : __LINE__;
}
} // namespace

/// @brief 世代付き借用、Device Lost 時の保持、遅延破棄と WARP での実コピーを検証する
int main(int a_count, char **a_args)
{
    const bool hardware = a_count == 2 && std::string_view{a_args[1]} == "--hardware";
    const auto selection = hardware ? cue::dx12::AdapterSelection::HardwareOnly : cue::dx12::AdapterSelection::Warp;
    if (const int result = test_named_views_and_clear(selection))
    {
        std::fprintf(stderr, "Named view or UAV clear test failed at line %d\n", result);
        return result;
    }
    std::printf("%s: named frame slots, Graphics R32_UINT and Compute R32_FLOAT mip 1 readback passed\n",
                hardware ? "Hardware" : "WARP");
    if (hardware)
    {
        return 0;
    }
    if (const int result = test_pooled_views())
    {
        std::fprintf(stderr, "Pooled view test failed at line %d\n", result);
        return result;
    }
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

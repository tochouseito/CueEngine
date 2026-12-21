#include <DX12/DX12GpuResourcePool.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include <DX12/DX12GpuResource.h>
#include <DX12/DX12PlacedResourceAllocator.h>
#include <DX12/DX12RenderDevice.h>
#include <Platform/Diagnostics.h>

namespace cue::dx12
{
namespace
{
std::atomic<std::uint64_t> g_nextResourcePoolId = 1;

/// @brief Pool ごとに再利用しない識別子を発行する
Result<std::uint64_t> next_pool_id()
{
    // 異なる Pool の Handle を混同しない識別子を割り当てる
    std::uint64_t id = g_nextResourcePoolId.load(std::memory_order_relaxed);
    while (id != (std::numeric_limits<std::uint64_t>::max)() &&
           !g_nextResourcePoolId.compare_exchange_weak(id, id + 1, std::memory_order_relaxed))
    {
    }
    if (id == (std::numeric_limits<std::uint64_t>::max)())
    {
        return Result<std::uint64_t>::failure({ErrorCategory::Fatal, "DX12GpuResourcePool.id_exhausted"});
    }
    return Result<std::uint64_t>::success(id);
}
} // namespace

/// @brief Pool 破棄後も Lease と GPU Completion の寿命を維持する
struct DX12GpuResourcePool::State final
{
    struct PendingUse final
    {
        GpuResourceAccess access;
        std::shared_ptr<ICommandCompletion> completion;
    };

    struct Slot final
    {
        std::unique_ptr<DX12GpuResource> resource;
        std::vector<PendingUse> pending;
        std::uint64_t generation = 1;
        std::size_t activeReaders = 0;
        bool hasActiveWriter = false;
        bool isRetired = false;
    };

    /// @brief 未確認の GPU 作業を待ち、失敗時は未完了 Resource の解放を防ぐ
    ~State()
    {
        for (Slot& slot : slots)
        {
            // 未完了の GPU 利用を待ってから Slot の資源を破棄する
            for (PendingUse& use : slot.pending)
            {
                auto result = use.completion->wait();
                if (!result.has_value())
                {
                    report_log_error("DX12GpuResourcePool", *result.try_error(), LogLevel::Fatal);
                    std::terminate();
                }
            }
        }
    }

    /// @brief Handle の Pool、世代、貸出状態を Mutex 保持中に確認する
    [[nodiscard]] bool is_current_locked(GpuResourceHandle a_handle) const noexcept
    {
        return a_handle.is_valid() && a_handle.poolId == poolId && a_handle.index < slots.size() &&
               slots[a_handle.index].resource && !slots[a_handle.index].isRetired &&
               slots[a_handle.index].generation == a_handle.generation;
    }

    /// @brief 完了が確認できた GPU 参照だけを外し、未完了と確認失敗の参照を保持する
    [[nodiscard]] static Result<void> collect_completed_uses_locked(Slot& a_slot)
    {
        std::optional<Error> firstError;
        bool hasException = false;
        // 走査中に例外を外へ出すと、移動済みの要素が pending に残るため Predicate 内で捕捉する
        std::erase_if(a_slot.pending, [&](const PendingUse& a_use) noexcept
        {
            try
            {
                auto status = a_use.completion->completion_status();
                if (const auto* isComplete = status.try_value())
                {
                    return *isComplete;
                }
                if (!firstError)
                {
                    firstError.emplace(std::move(*status.try_error()));
                }
            }
            catch (...)
            {
                hasException = true;
            }
            return false;
        });
        if (firstError)
        {
            return Result<void>::failure(std::move(*firstError));
        }
        if (hasException)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "GpuResourcePool.completion.exception"});
        }
        return Result<void>::success();
    }

    /// @brief 残る利用がない退役 Slot を回収する。空き Slot 配列の容量は登録時に確保済み
    [[nodiscard]] bool release_retired_slot_locked(std::uint32_t a_index) noexcept
    {
        Slot& slot = slots[a_index];
        if (!slot.resource || !slot.isRetired || slot.activeReaders != 0 || slot.hasActiveWriter || !slot.pending.empty())
        {
            return false;
        }
        slot.resource.reset();
        if (slot.generation != (std::numeric_limits<std::uint64_t>::max)())
        {
            freeSlots.push_back(a_index);
        }
        return true;
    }

    std::mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    std::vector<Slot> slots;
    std::vector<std::uint32_t> freeSlots;
    std::uint64_t poolId = 0;
    bool isClosed = false;
};

/// @brief 借用期間に Resource を保持し、提出済み Completion を Slot へ登録する
class DX12GpuResourcePool::Lease final : public IGpuResourceLease
{
public:
    /// @brief Pool の共有状態と借用中 Resource を保持する
    Lease(std::shared_ptr<State> a_state, std::uint32_t a_index, DX12GpuResource* a_resource,
          GpuResourceAccess a_access) noexcept
        : m_state(std::move(a_state)), m_index(a_index), m_resource(a_resource), m_access(a_access)
    {
    }

    /// @brief 借用を返し、破棄予約済み Slot の回収を試みる
    ~Lease() override
    {
        std::lock_guard lock(m_state->mutex);
        State::Slot& slot = m_state->slots[m_index];
        if (m_access == GpuResourceAccess::Read)
        {
            --slot.activeReaders;
        }
        else
        {
            slot.hasActiveWriter = false;
        }
        try
        {
            auto collected = State::collect_completed_uses_locked(slot);
            if (collected.has_value())
            {
                static_cast<void>(m_state->release_retired_slot_locked(m_index));
            }
        }
        catch (...)
        {
            // 返却は失敗を返せない。診断の確保にも失敗した場合は Slot を明示回収まで保持する
        }
    }

    /// @brief 借用中の Resource を非所有で返す
    [[nodiscard]] IGpuResource* resource() const noexcept override
    {
        return m_resource;
    }

    /// @brief GPU 提出の完了点を一度だけ記録し、未完了なら後続の競合 Access を拒否する
    [[nodiscard]] Result<void> mark_submitted(std::shared_ptr<ICommandCompletion> a_completion) override
    {
        if (!a_completion || m_isSubmitted)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourceLease.mark_submitted"});
        }
        std::lock_guard lock(m_state->mutex);
        State::Slot& slot = m_state->slots[m_index];
        // acquire 時に active な Lease 数まで容量を確保済みなので提出後に再配置しない
        slot.pending.push_back({m_access, std::move(a_completion)});
        m_isSubmitted = true;
        return Result<void>::success();
    }

private:
    std::shared_ptr<State> m_state;
    std::uint32_t m_index;
    DX12GpuResource* m_resource;
    GpuResourceAccess m_access;
    bool m_isSubmitted = false;
};

/// @brief create の内部でのみ空の Pool を構築する
DX12GpuResourcePool::DX12GpuResourcePool(CreateToken) noexcept
{
}

/// @brief Device の参照と Pool 固有 ID を持つ共有状態を作る
Result<std::unique_ptr<DX12GpuResourcePool>> DX12GpuResourcePool::create(DX12RenderDevice& a_device)
{
    using PoolResult = Result<std::unique_ptr<DX12GpuResourcePool>>;
    if (!a_device.device())
    {
        return PoolResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.create.device"});
    }
    auto idResult = next_pool_id();
    if (!idResult.has_value())
    {
        return PoolResult::failure(*idResult.try_error());
    }
    try
    {
        auto pool = std::make_unique<DX12GpuResourcePool>(CreateToken{});
        pool->m_state = std::make_shared<State>();
        pool->m_state->device = a_device.device();
        pool->m_state->poolId = idResult.take_value();
        // 一時資源と Alias 用の Placed Heap 管理を Pool に接続する
        auto allocatorResult = DX12PlacedResourceAllocator::create(a_device);
        if (!allocatorResult.has_value())
        {
            return PoolResult::failure(*allocatorResult.try_error());
        }
        pool->m_placedAllocator = allocatorResult.take_value();
        return PoolResult::success(std::move(pool));
    }
    catch (const std::bad_alloc&)
    {
        return PoolResult::failure({ErrorCategory::PlatformFailure, "DX12GpuResourcePool.create.allocation"});
    }
}

/// @brief Pool 停止を試み、返却待ち Lease があれば共有状態を維持する
DX12GpuResourcePool::~DX12GpuResourcePool()
{
    auto result = shutdown();
    if (!result.has_value())
    {
        report_log_error("DX12GpuResourcePool.shutdown", *result.try_error(), LogLevel::Error);
    }
}

/// @brief Buffer を作成して Pool の Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::create_buffer(GpuBufferDesc a_desc)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                       "DX12GpuResourcePool.create_buffer.closed"});
        }
    }
    try
    {
        // 通常 Buffer を生成し、成功した実体だけを Slot へ登録する
        auto resourceResult = DX12GpuResource::create_buffer(*m_state->device.Get(), a_desc);
        if (!resourceResult.has_value())
        {
            return Result<GpuResourceHandle>::failure(*resourceResult.try_error());
        }
        return insert_resource(resourceResult.take_value());
    }
    catch (const std::bad_alloc&)
    {
        return Result<GpuResourceHandle>::failure({ErrorCategory::PlatformFailure,
                                                   "DX12GpuResourcePool.create_buffer.allocation"});
    }
}

/// @brief 一次元 Texture を作成して Pool の Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::create_texture1d(GpuTexture1DDesc a_desc)
{
    return create_texture([&](ID3D12Device &a_device) { return DX12GpuResource::create_texture1d(a_device, a_desc); });
}

/// @brief 三次元 Texture を作成して Pool の Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::create_texture3d(GpuTexture3DDesc a_desc)
{
    return create_texture([&](ID3D12Device &a_device) { return DX12GpuResource::create_texture3d(a_device, a_desc); });
}

/// @brief 二次元 Texture を作成して Pool の Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::create_texture2d(GpuTexture2DDesc a_desc)
{
    return create_texture([&](ID3D12Device &a_device) { return DX12GpuResource::create_texture2d(a_device, a_desc); });
}

/// @brief Native 生成中は Lock を放し、登録時に停止状態を再検証する
template <class Factory> Result<GpuResourceHandle> DX12GpuResourcePool::create_texture(Factory a_factory)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                       "DX12GpuResourcePool.create_texture.closed"});
        }
    }
    try
    {
        // Texture の生成と所有登録を一つの成功結果へまとめる
        auto resourceResult = a_factory(*m_state->device.Get());
        if (!resourceResult.has_value())
        {
            return Result<GpuResourceHandle>::failure(*resourceResult.try_error());
        }
        return insert_resource(resourceResult.take_value());
    }
    catch (const std::bad_alloc&)
    {
        return Result<GpuResourceHandle>::failure({ErrorCategory::PlatformFailure,
                                                   "DX12GpuResourcePool.create_texture.allocation"});
    }
}

/// @brief FrameGraph 用 Default Buffer を Placed Heap に作る
Result<GpuResourceHandle> DX12GpuResourcePool::create_transient_buffer(GpuBufferDesc a_desc)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                       "DX12GpuResourcePool.create_transient_buffer.closed"});
        }
    }
    // 一時 Buffer の実体を共通 Heap の空き領域へ配置する
    auto resourceResult = m_placedAllocator->create_buffer(a_desc);
    if (!resourceResult.has_value())
    {
        return Result<GpuResourceHandle>::failure(*resourceResult.try_error());
    }
    return insert_resource(resourceResult.take_value());
}

/// @brief FrameGraph 用 Texture を Placed Heap に作る
Result<GpuResourceHandle> DX12GpuResourcePool::create_transient_texture2d(GpuTexture2DDesc a_desc)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                       "DX12GpuResourcePool.create_transient_texture2d.closed"});
        }
    }
    auto resourceResult = m_placedAllocator->create_texture2d(a_desc);
    if (!resourceResult.has_value())
    {
        return Result<GpuResourceHandle>::failure(*resourceResult.try_error());
    }
    return insert_resource(resourceResult.take_value());
}

/// @brief 同じ Placed 領域の Buffer 群を失敗時にまとめて Rollback する
Result<std::vector<GpuResourceHandle>> DX12GpuResourcePool::create_alias_buffers(
    std::span<const GpuBufferDesc> a_descs)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<std::vector<GpuResourceHandle>>::failure(
                {ErrorCategory::InvalidState, "DX12GpuResourcePool.create_alias_buffers.closed"});
        }
    }
    // 使用期間を共有する Buffer 群を一括生成する
    auto result = m_placedAllocator->create_alias_buffers(a_descs);
    if (!result.has_value())
    {
        return Result<std::vector<GpuResourceHandle>>::failure(*result.try_error());
    }
    return insert_resources(result.take_value());
}

/// @brief 同じ Placed 領域の Texture 群を失敗時にまとめて Rollback する
Result<std::vector<GpuResourceHandle>> DX12GpuResourcePool::create_alias_texture2ds(
    std::span<const GpuTexture2DDesc> a_descs)
{
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isClosed)
        {
            return Result<std::vector<GpuResourceHandle>>::failure(
                {ErrorCategory::InvalidState, "DX12GpuResourcePool.create_alias_texture2ds.closed"});
        }
    }
    // 使用期間を共有する Texture 群を一括生成する
    auto result = m_placedAllocator->create_alias_texture2ds(a_descs);
    if (!result.has_value())
    {
        return Result<std::vector<GpuResourceHandle>>::failure(*result.try_error());
    }
    return insert_resources(result.take_value());
}

/// @brief 世代を検証し、GPU 利用と CPU 記録の競合を防ぐ Lease を貸す
Result<gpuResourceLease> DX12GpuResourcePool::acquire(GpuResourceHandle a_handle, GpuResourceAccess a_access)
{
    using LeaseResult = Result<gpuResourceLease>;
    if (a_access != GpuResourceAccess::Read && a_access != GpuResourceAccess::Write)
    {
        return LeaseResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.acquire.access"});
    }
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed)
    {
        return LeaseResult::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire.closed"});
    }
    if (!m_state->is_current_locked(a_handle))
    {
        return LeaseResult::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.acquire.handle"});
    }
    State::Slot& slot = m_state->slots[a_handle.index];
    auto collected = State::collect_completed_uses_locked(slot);
    if (!collected.has_value())
    {
        return LeaseResult::failure(std::move(*collected.try_error()));
    }
    if (slot.hasActiveWriter || (a_access == GpuResourceAccess::Write && slot.activeReaders != 0))
    {
        return LeaseResult::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire.active_conflict"});
    }
    // CPU 借用に加えて、未完了の GPU 読み書きとの競合を確認する
    for (const State::PendingUse& use : slot.pending)
    {
        if (a_access == GpuResourceAccess::Write || use.access == GpuResourceAccess::Write)
        {
            return LeaseResult::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire.gpu_conflict"});
        }
    }

    try
    {
        // 同時借用の全員が提出後に一件ずつ追加できる容量を、提出前に確保する
        slot.pending.reserve(slot.pending.size() + slot.activeReaders + (slot.hasActiveWriter ? 1 : 0) + 1);
        // Lease が生存する間は Slot の資源と共有状態を保持する
        auto lease = std::make_unique<Lease>(m_state, a_handle.index, slot.resource.get(), a_access);
        if (a_access == GpuResourceAccess::Read)
        {
            ++slot.activeReaders;
        }
        else
        {
            slot.hasActiveWriter = true;
        }
        return LeaseResult::success(std::move(lease));
    }
    catch (const std::bad_alloc&)
    {
        return LeaseResult::failure({ErrorCategory::PlatformFailure, "DX12GpuResourcePool.acquire.allocation"});
    }
}

/// @brief Lease を取得せず CPU 競合と提出済み GPU 参照の完了状態を調べる
Result<bool> DX12GpuResourcePool::can_acquire(GpuResourceHandle a_handle, GpuResourceAccess a_access) const
{
    if (a_access != GpuResourceAccess::Read && a_access != GpuResourceAccess::Write)
    {
        return Result<bool>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.can_acquire.access"});
    }
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed || !m_state->is_current_locked(a_handle))
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.can_acquire.handle"});
    }
    const auto &slot = m_state->slots[a_handle.index];
    bool isAvailable = !slot.hasActiveWriter && (a_access != GpuResourceAccess::Write || slot.activeReaders == 0);
    for (const auto &use : slot.pending)
    {
        // 完了点を非待機で確認し、今すぐ借用可能かだけを返す
        auto status = use.completion->completion_status();
        if (!status.has_value())
        {
            return Result<bool>::failure(*status.try_error());
        }
        if (!*status.try_value() && (a_access == GpuResourceAccess::Write || use.access == GpuResourceAccess::Write))
        {
            isAvailable = false;
        }
    }
    return Result<bool>::success(isAvailable);
}

/// @brief GPU 完了待機を Pool Mutex の外で行い、待機後の世代・停止・CPU 競合を再検証する
Result<gpuResourceLease> DX12GpuResourcePool::acquire_wait(GpuResourceHandle a_handle, GpuResourceAccess a_access)
{
    const auto state = m_state;
    for (;;)
    {
        // まず通常の借用を試し、GPU 競合だけを完了待ちへ切り替える
        auto leaseResult = acquire(a_handle, a_access);
        if (leaseResult.has_value() || leaseResult.try_error()->operation != "DX12GpuResourcePool.acquire.gpu_conflict")
        {
            return leaseResult;
        }
        std::shared_ptr<ICommandCompletion> pending;
        {
            std::lock_guard lock(state->mutex);
            // Resource の Pointer は待機区間へ持ち出さず、Completion の所有権だけを保持する
            if (state->isClosed || !state->is_current_locked(a_handle))
            {
                return Result<gpuResourceLease>::failure(
                    {ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire_wait.unavailable"});
            }
            auto& slot = state->slots[a_handle.index];
            if (slot.hasActiveWriter || (a_access == GpuResourceAccess::Write && slot.activeReaders != 0))
            {
                return Result<gpuResourceLease>::failure(
                    {ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire.active_conflict"});
            }
            for (const auto& use : slot.pending)
            {
                if (a_access == GpuResourceAccess::Write || use.access == GpuResourceAccess::Write)
                {
                    pending = use.completion;
                    break;
                }
            }
        }
        if (!pending)
        {
            continue;
        }
        // 競合する GPU 完了点を Lock の外で待つ
        auto waitResult = pending->wait();
        if (!waitResult.has_value())
        {
            return Result<gpuResourceLease>::failure(*waitResult.try_error());
        }
        auto status = pending->completion_status();
        if (!status.has_value())
        {
            return Result<gpuResourceLease>::failure(std::move(*status.try_error()));
        }
        if (!*status.try_value())
        {
            return Result<gpuResourceLease>::failure(
                {ErrorCategory::InvalidState, "DX12GpuResourcePool.acquire_wait.incomplete"});
        }
    }
}

/// @brief Handle を無効化し、借用と GPU 参照の両方が終わるまで実体を保つ
Result<void> DX12GpuResourcePool::retire(GpuResourceHandle a_handle)
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed || !m_state->is_current_locked(a_handle))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "DX12GpuResourcePool.retire.handle"});
    }
    State::Slot& slot = m_state->slots[a_handle.index];
    // 完了確認が失敗したときに、退役を拒否した Handle の世代を進めない
    auto collected = State::collect_completed_uses_locked(slot);
    if (!collected.has_value())
    {
        return collected;
    }
    slot.isRetired = true;
    if (slot.generation < (std::numeric_limits<std::uint64_t>::max)())
    {
        ++slot.generation;
    }
    static_cast<void>(m_state->release_retired_slot_locked(a_handle.index));
    return Result<void>::success();
}

/// @brief 全 Slot の完了済み使用を除き、安全な破棄予約を回収する
Result<std::size_t> DX12GpuResourcePool::collect()
{
    std::lock_guard lock(m_state->mutex);
    std::size_t released = 0;
    std::optional<Error> firstError;
    for (std::size_t index = 0; index < m_state->slots.size(); ++index)
    {
        auto collected = State::collect_completed_uses_locked(m_state->slots[index]);
        if (!collected.has_value())
        {
            if (!firstError)
            {
                firstError.emplace(std::move(*collected.try_error()));
            }
            continue;
        }
        released += m_state->release_retired_slot_locked(static_cast<std::uint32_t>(index)) ? 1 : 0;
    }
    if (firstError)
    {
        return Result<std::size_t>::failure(std::move(*firstError));
    }
    return Result<std::size_t>::success(released);
}

/// @brief 新規利用を止め、GPU 完了を確認した後にすべての Resource を解放する
Result<void> DX12GpuResourcePool::shutdown()
{
    if (!m_state)
    {
        return Result<void>::success();
    }
    std::lock_guard lock(m_state->mutex);
    m_state->isClosed = true;
    // CPU Lease が残る場合は Pool の停止を拒否する
    for (const State::Slot& slot : m_state->slots)
    {
        if (slot.activeReaders != 0 || slot.hasActiveWriter)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "DX12GpuResourcePool.shutdown.active_lease"});
        }
    }
    for (State::Slot& slot : m_state->slots)
    {
        for (State::PendingUse& use : slot.pending)
        {
            // 最後の GPU 利用が終わるまで Native 資源を保持する
            auto result = use.completion->wait();
            if (!result.has_value())
            {
                return result;
            }
        }
    }
    m_state->slots.clear();
    m_state->freeSlots.clear();
    return Result<void>::success();
}

/// @brief 生成した Resource を再利用可能な Slot または新規 Slot に収める
Result<GpuResourceHandle> DX12GpuResourcePool::insert_resource(std::unique_ptr<DX12GpuResource> a_resource)
{
    std::lock_guard lock(m_state->mutex);
    if (m_state->isClosed)
    {
        return Result<GpuResourceHandle>::failure({ErrorCategory::InvalidState,
                                                   "DX12GpuResourcePool.insert_resource.closed"});
    }
    std::uint32_t index = 0;
    if (!m_state->freeSlots.empty())
    {
        index = m_state->freeSlots.back();
        m_state->freeSlots.pop_back();
    }
    else
    {
        if (m_state->slots.size() >= (std::numeric_limits<std::uint32_t>::max)())
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::Fatal,
                                                       "DX12GpuResourcePool.insert_resource.slot_exhausted"});
        }
        index = static_cast<std::uint32_t>(m_state->slots.size());
        try
        {
            // Lease の破棄中の push_back を無例外に保ち、容量は段階的に増やす
            const std::size_t required = m_state->slots.size() + 1;
            if (m_state->freeSlots.capacity() < required)
            {
                const std::size_t doubled = m_state->freeSlots.capacity() == 0
                                                ? 1
                                                : m_state->freeSlots.capacity() * 2;
                m_state->freeSlots.reserve(doubled > required ? doubled : required);
            }
            m_state->slots.emplace_back();
        }
        catch (const std::bad_alloc&)
        {
            return Result<GpuResourceHandle>::failure({ErrorCategory::PlatformFailure,
                                                       "DX12GpuResourcePool.insert_resource.allocation"});
        }
    }
    State::Slot& slot = m_state->slots[index];
    slot.resource = std::move(a_resource);
    slot.isRetired = false;
    return Result<GpuResourceHandle>::success({index, slot.generation, m_state->poolId});
}

/// @brief Group 内の一部だけが Pool に残らないよう Handle をまとめて登録する
Result<std::vector<GpuResourceHandle>> DX12GpuResourcePool::insert_resources(
    std::vector<std::unique_ptr<DX12GpuResource>> a_resources)
{
    using HandlesResult = Result<std::vector<GpuResourceHandle>>;
    std::vector<GpuResourceHandle> handles;
    try
    {
        handles.reserve(a_resources.size());
    }
    catch (const std::bad_alloc&)
    {
        return HandlesResult::failure({ErrorCategory::PlatformFailure,
                                       "DX12GpuResourcePool.insert_resources.allocation"});
    }
    for (auto& resource : a_resources)
    {
        // 一括生成した実体を順に Handle へ変換する
        auto result = insert_resource(std::move(resource));
        if (!result.has_value())
        {
            const auto error = *result.try_error();
            // 途中で登録に失敗した場合は、既に登録した分も退役させる
            for (const auto handle : handles)
            {
                auto retireResult = retire(handle);
                if (!retireResult.has_value())
                {
                    return HandlesResult::failure(*retireResult.try_error());
                }
            }
            auto collectResult = collect();
            if (!collectResult.has_value())
            {
                return HandlesResult::failure(*collectResult.try_error());
            }
            return HandlesResult::failure(error);
        }
        handles.push_back(result.take_value());
    }
    return HandlesResult::success(std::move(handles));
}
} // namespace cue::dx12

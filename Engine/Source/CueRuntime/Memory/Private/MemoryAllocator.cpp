#include <Memory/MemoryAllocator.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <memory_resource>
#include <mutex>
#include <new>
#include <utility>

#include <Memory/MemoryActivity.h>
#include <Memory/MemoryBudget.h>

#include "MemoryError.h"

namespace cue
{
namespace detail
{
struct MemoryState final
{
    /// @brief 確保予約と成功済みの使用量を同じ上限で管理する
    explicit MemoryState(MemoryAllocatorDesc a_desc) : limit(a_desc.byteLimit), budget(std::move(a_desc.budget))
    {
    }

    /// @brief 最後の Buffer は Allocator の破棄後でも同じ共有予算へ返却する
    void release(std::size_t a_size) noexcept
    {
        std::lock_guard lock(mutex);
        statistics.allocatedBytes -= a_size;
        --statistics.allocationCount;
        if (budget)
        {
            budget->release(a_size);
        }
    }

    const std::size_t limit;
    const std::shared_ptr<MemoryBudget> budget;
    std::mutex mutex;
    MemoryStatistics statistics;
    std::size_t totalAllocatedBytes = 0;
    std::size_t pendingBytes = 0;
    bool isStopped = false;
};
} // namespace detail

namespace
{
#if defined(CUE_ENABLE_MEMORY_ACTIVITY)
std::atomic<std::uint64_t> s_allocatedBytes{0};
std::atomic<std::uint64_t> s_releasedBytes{0};
#endif
/// @brief 両方の確保経路で返却と使用量の減算を共有する。未公開の領域は集計に含まれない
void release_allocation(void *a_data, std::size_t a_size, std::size_t a_alignment,
                        detail::MemoryState *a_owner) noexcept
{
    std::pmr::new_delete_resource()->deallocate(a_data, a_size, a_alignment);
    if (a_owner)
    {
        a_owner->release(a_size);
#if defined(CUE_ENABLE_MEMORY_ACTIVITY)
        s_releasedBytes.fetch_add(a_size, std::memory_order_relaxed);
#endif
    }
}
} // namespace

/// @brief 返却を先に取得し、同じ領域の確保が未反映になる区間を最小化する
MemoryActivity memory_activity() noexcept
{
#if defined(CUE_ENABLE_MEMORY_ACTIVITY)
    const auto released = s_releasedBytes.load(std::memory_order_relaxed);
    return {s_allocatedBytes.load(std::memory_order_relaxed), released};
#else
    return {};
#endif
}

void MemoryBuffer::Deleter::operator()(std::byte *a_data) const noexcept
{
    release_allocation(a_data, size, alignment, owner.get());
}

MemoryBuffer::MemoryBuffer(storage a_data) noexcept : m_data(std::move(a_data))
{
}

std::span<std::byte> MemoryBuffer::bytes() & noexcept
{
    return m_data ? std::span{m_data.get(), size()} : std::span<std::byte>{};
}

std::span<const std::byte> MemoryBuffer::bytes() const & noexcept
{
    return m_data ? std::span<const std::byte>{m_data.get(), size()} : std::span<const std::byte>{};
}

std::size_t MemoryBuffer::size() const noexcept
{
    return m_data ? m_data.get_deleter().size : 0;
}

std::size_t MemoryBuffer::alignment() const noexcept
{
    return m_data ? m_data.get_deleter().alignment : 0;
}

void MemoryBuffer::reset() noexcept
{
    m_data.reset();
    m_data.get_deleter() = {};
}

Result<std::unique_ptr<MemoryAllocator>> MemoryAllocator::create(MemoryAllocatorDesc a_desc)
{
    using allocatorResult = Result<std::unique_ptr<MemoryAllocator>>;
    try
    {
        return allocatorResult::success(std::make_unique<MemoryAllocator>(CreateToken{}, a_desc));
    }
    catch (const std::bad_alloc &)
    {
        return allocatorResult::failure(detail::memory_error(ErrorCategory::PlatformFailure,
                                                               "MemoryAllocator.create.allocation"));
    }
}

MemoryAllocator::MemoryAllocator(CreateToken, MemoryAllocatorDesc a_desc)
    : m_state(std::make_shared<detail::MemoryState>(std::move(a_desc)))
{
}

MemoryAllocator::~MemoryAllocator()
{
    shutdown();
}

std::pmr::memory_resource *MemoryAllocator::resource() noexcept
{
    return this;
}

std::shared_ptr<MemoryBudget> MemoryAllocator::budget() const noexcept
{
    return m_state->budget;
}

void *MemoryAllocator::do_allocate(std::size_t a_bytes, std::size_t a_alignment)
{
    // 0 バイト要求も PMR にアドレスを返し、返却時に同じ実サイズを使う
    auto result = allocate((std::max)(a_bytes, std::size_t{1}), a_alignment);
    if (!result.has_value())
    {
        throw std::bad_alloc{};
    }
    auto buffer = result.take_value();
    // PMR は Container の破棄・再確保で do_deallocate へ戻す。Allocator が集計を保持する
    return buffer.m_data.release();
}

void MemoryAllocator::do_deallocate(void *a_data, std::size_t a_bytes, std::size_t a_alignment) noexcept
{
    release_allocation(a_data, (std::max)(a_bytes, std::size_t{1}),
                       (std::max)(a_alignment, alignof(std::max_align_t)), m_state.get());
}

bool MemoryAllocator::do_is_equal(const std::pmr::memory_resource &a_other) const noexcept
{
    return this == &a_other;
}

Result<MemoryBuffer> MemoryAllocator::allocate(std::size_t a_size, std::size_t a_alignment) const
{
    using bufferResult = Result<MemoryBuffer>;
    if (!std::has_single_bit(a_alignment))
    {
        return bufferResult::failure(detail::memory_error(ErrorCategory::InvalidArgument, "MemoryAllocator.alignment"));
    }

    {
        std::unique_lock lock(m_state->mutex);
        if (m_state->isStopped)
        {
            lock.unlock();
            return bufferResult::failure(detail::memory_error(ErrorCategory::InvalidState, "MemoryAllocator.stopped"));
        }
        if (a_size == 0)
        {
            return bufferResult::success({});
        }
        if (a_size > m_state->limit - m_state->statistics.allocatedBytes - m_state->pendingBytes)
        {
            lock.unlock();
            return bufferResult::failure(detail::memory_error(ErrorCategory::PlatformFailure, "MemoryAllocator.capacity"));
        }
        // 個別の上限を確認してから用途全体の上限も予約する。逆方向のロック取得は行わない
        if (m_state->budget && !m_state->budget->reserve(a_size))
        {
            lock.unlock();
            return bufferResult::failure(detail::memory_error(ErrorCategory::PlatformFailure, "MemoryAllocator.budget"));
        }
        m_state->pendingBytes += a_size;
    }

    // 基盤による確保と解放で同じ値を使い、標準のアラインメントより小さい指定も満たす
    const auto alignment = (std::max)(a_alignment, alignof(std::max_align_t));
    MemoryBuffer::storage allocated(nullptr, {nullptr, a_size, alignment});
    try
    {
        allocated.reset(static_cast<std::byte *>(std::pmr::new_delete_resource()->allocate(a_size, alignment)));
    }
    catch (const std::bad_alloc &)
    {
        {
            std::lock_guard lock(m_state->mutex);
            m_state->pendingBytes -= a_size;
            if (m_state->budget)
            {
                m_state->budget->finish_reservation(a_size, false);
            }
        }
        return bufferResult::failure(detail::memory_error(ErrorCategory::PlatformFailure, "MemoryAllocator.allocation"));
    }
    {
        std::unique_lock lock(m_state->mutex);
        m_state->pendingBytes -= a_size;
        if (m_state->budget)
        {
            m_state->budget->finish_reservation(a_size, !m_state->isStopped);
        }
        // 確保中に停止した場合、公開せず一時 Owner に解放させる
        if (m_state->isStopped)
        {
            lock.unlock();
            return bufferResult::failure(detail::memory_error(ErrorCategory::InvalidState, "MemoryAllocator.stopped"));
        }
        auto &stats = m_state->statistics;
        stats.allocatedBytes += a_size;
        m_state->totalAllocatedBytes += a_size;
        stats.peakAllocatedBytes = (std::max)(stats.peakAllocatedBytes, stats.allocatedBytes);
        ++stats.allocationCount;
        allocated.get_deleter().owner = m_state;
#if defined(CUE_ENABLE_MEMORY_ACTIVITY)
        s_allocatedBytes.fetch_add(a_size, std::memory_order_relaxed);
#endif
    }
    return bufferResult::success(MemoryBuffer(std::move(allocated)));
}

Result<void> MemoryAllocator::reallocate(MemoryBuffer &a_buffer, std::size_t a_size) const
{
    if (a_buffer.m_data && a_buffer.m_data.get_deleter().owner != m_state)
    {
        return Result<void>::failure(detail::memory_error(ErrorCategory::InvalidArgument,
                                                            "MemoryAllocator.foreign_buffer"));
    }
    if (a_size == 0)
    {
        a_buffer.reset();
        return Result<void>::success();
    }
    if (a_buffer.size() == a_size)
    {
        return Result<void>::success();
    }

    auto result = allocate(a_size, a_buffer.m_data ? a_buffer.alignment() : alignof(std::max_align_t));
    if (!result.has_value())
    {
        return Result<void>::failure(std::move(*result.try_error()));
    }
    auto next = result.take_value();
    const auto preserved = (std::min)(a_buffer.size(), a_size);
    if (preserved != 0)
    {
        std::memcpy(next.bytes().data(), a_buffer.bytes().data(), preserved);
    }
    a_buffer = std::move(next);
    return Result<void>::success();
}

MemoryStatistics MemoryAllocator::statistics() const noexcept
{
    std::lock_guard lock(m_state->mutex);
    return m_state->statistics;
}

std::size_t MemoryAllocator::total_allocated_bytes() const noexcept
{
    std::lock_guard lock(m_state->mutex);
    return m_state->totalAllocatedBytes;
}

void MemoryAllocator::shutdown() noexcept
{
    std::lock_guard lock(m_state->mutex);
    m_state->isStopped = true;
}
} // namespace cue

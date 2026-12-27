#include <Memory/PagePool.h>

#include <algorithm>
#include <bit>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

#include <Memory/MemoryBudget.h>

#include "MemoryError.h"

namespace cue
{
namespace detail
{
struct PagePoolState final
{
    /// @brief 返却時に追加確保を行わずに保持できるようにする
    explicit PagePoolState(PagePoolDesc a_desc, std::shared_ptr<MemoryBudget> a_budget)
        : desc(a_desc), budget(std::move(a_budget))
    {
        retained.reserve(desc.maxRetainedPages);
    }

    /// @brief ロック中に貸出しの使用量を更新する
    void count_lease() noexcept
    {
        ++inUsePages;
        peakInUsePages = (std::max)(peakInUsePages, inUsePages);
    }

    const PagePoolDesc desc;
    const std::shared_ptr<MemoryBudget> budget;
    std::mutex mutex;
    std::vector<MemoryBuffer> retained;
    std::size_t inUsePages = 0;
    std::size_t peakInUsePages = 0;
    std::size_t pendingPages = 0;
    bool isStopped = false;
};
} // namespace detail

PageLease::PageLease(MemoryBuffer a_buffer, std::shared_ptr<detail::PagePoolState> a_state) noexcept
    : m_buffer(std::move(a_buffer)), m_state(std::move(a_state))
{
}

PageLease &PageLease::operator=(PageLease &&a_other) noexcept
{
    if (this != &a_other)
    {
        reset();
        m_buffer = std::move(a_other.m_buffer);
        m_state = std::move(a_other.m_state);
    }
    return *this;
}

PageLease::~PageLease()
{
    reset();
}

std::span<std::byte> PageLease::bytes() & noexcept
{
    return m_buffer.bytes();
}

std::span<const std::byte> PageLease::bytes() const & noexcept
{
    return m_buffer.bytes();
}

std::size_t PageLease::size() const noexcept
{
    return m_buffer.size();
}

std::size_t PageLease::alignment() const noexcept
{
    return m_buffer.alignment();
}

void PageLease::reset() noexcept
{
    auto state = std::move(m_state);
    if (!state)
    {
        return;
    }

    auto released = std::move(m_buffer);
    {
        std::lock_guard lock(state->mutex);
        if (!state->isStopped && state->retained.size() < state->desc.maxRetainedPages)
        {
            --state->inUsePages;
            state->retained.push_back(std::move(released));
            if (state->budget)
            {
                state->budget->retain_page(state->desc.pageSize);
            }
            return;
        }
    }
    // 解放完了まで貸出し枠を残し、同時の確保が上限を越えないようにする
    released.reset();
    std::lock_guard lock(state->mutex);
    --state->inUsePages;
}

Result<std::unique_ptr<PagePool>> PagePool::create(const MemoryAllocator &a_allocator, PagePoolDesc a_desc)
{
    using poolResult = Result<std::unique_ptr<PagePool>>;
    if (a_desc.pageSize == 0 || a_desc.maxPages == 0 || !std::has_single_bit(a_desc.alignment) ||
        a_desc.maxRetainedPages > a_desc.maxPages ||
        a_desc.maxPages > (std::numeric_limits<std::size_t>::max)() / a_desc.pageSize)
    {
        return poolResult::failure(detail::memory_error(ErrorCategory::InvalidArgument, "PagePool.desc"));
    }

    try
    {
        return poolResult::success(std::make_unique<PagePool>(CreateToken{}, a_allocator, a_desc));
    }
    catch (const std::length_error &)
    {
        return poolResult::failure(detail::memory_error(ErrorCategory::InvalidArgument, "PagePool.retained_limit"));
    }
    catch (const std::bad_alloc &)
    {
        return poolResult::failure(detail::memory_error(ErrorCategory::PlatformFailure, "PagePool.create.allocation"));
    }
}

PagePool::PagePool(CreateToken, const MemoryAllocator &a_allocator, PagePoolDesc a_desc)
    : m_allocator(a_allocator), m_state(std::make_shared<detail::PagePoolState>(a_desc, a_allocator.budget()))
{
}

PagePool::~PagePool()
{
    shutdown();
}

Result<PageLease> PagePool::acquire()
{
    using pageResult = Result<PageLease>;
    {
        std::unique_lock lock(m_state->mutex);
        if (m_state->isStopped)
        {
            lock.unlock();
            return pageResult::failure(detail::memory_error(ErrorCategory::InvalidState, "PagePool.stopped"));
        }
        if (!m_state->retained.empty())
        {
            auto page = std::move(m_state->retained.back());
            m_state->retained.pop_back();
            if (m_state->budget)
            {
                m_state->budget->remove_retained(m_state->desc.pageSize, true);
            }
            m_state->count_lease();
            return pageResult::success(PageLease(std::move(page), m_state));
        }
        if (m_state->inUsePages + m_state->pendingPages >= m_state->desc.maxPages)
        {
            lock.unlock();
            return pageResult::failure(detail::memory_error(ErrorCategory::PlatformFailure, "PagePool.capacity"));
        }
        // 複数 Thread の新規確保が上限を越えないよう、先に貸出し枠を予約する
        ++m_state->pendingPages;
    }

    auto allocated = [&]() -> Result<MemoryBuffer>
    {
        try
        {
            // 下位 Allocator を呼ぶ間は Pool のロックを保持しない
            return m_allocator.allocate(m_state->desc.pageSize, m_state->desc.alignment);
        }
        catch (...)
        {
            // Error 生成等が例外で終了しても、次回の貸出しに予約枠を残さない
            std::lock_guard lock(m_state->mutex);
            --m_state->pendingPages;
            throw;
        }
    }();
    std::unique_lock lock(m_state->mutex);
    --m_state->pendingPages;
    if (m_state->isStopped)
    {
        lock.unlock();
        return pageResult::failure(detail::memory_error(ErrorCategory::InvalidState, "PagePool.stopped"));
    }
    if (!allocated.has_value())
    {
        return pageResult::failure(std::move(*allocated.try_error()));
    }
    m_state->count_lease();
    return pageResult::success(PageLease(allocated.take_value(), m_state));
}

PagePoolStatistics PagePool::statistics() const noexcept
{
    std::lock_guard lock(m_state->mutex);
    const auto pageSize = m_state->desc.pageSize;
    const auto retainedPages = m_state->retained.size();
    return {m_state->inUsePages, retainedPages, m_state->peakInUsePages,
            m_state->inUsePages * pageSize, retainedPages * pageSize, m_state->peakInUsePages * pageSize};
}

void PagePool::shutdown() noexcept
{
    std::lock_guard lock(m_state->mutex);
    m_state->isStopped = true;
    // 複数の停止呼出しがあっても、戻る時点で保持分の解放を確認できるよう直列に回収する
    // Allocator は Pool を参照せず、新規確保も Pool のロックを外して行う
    if (m_state->budget)
    {
        m_state->budget->remove_retained(m_state->retained.size() * m_state->desc.pageSize, false);
    }
    std::vector<MemoryBuffer>{}.swap(m_state->retained);
}
} // namespace cue

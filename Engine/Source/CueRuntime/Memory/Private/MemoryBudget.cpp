#include <Memory/MemoryBudget.h>

#include <algorithm>

namespace cue
{
bool MemoryBudget::set_byte_limit(std::size_t a_limit) noexcept
{
    std::lock_guard lock(m_mutex);
    if (a_limit < m_statistics.allocatedBytes + m_statistics.pendingBytes)
    {
        return false;
    }
    m_statistics.byteLimit = a_limit;
    return true;
}

MemoryBudgetStatistics MemoryBudget::statistics() const noexcept
{
    std::lock_guard lock(m_mutex);
    return m_statistics;
}

bool MemoryBudget::reserve(std::size_t a_bytes) noexcept
{
    std::lock_guard lock(m_mutex);
    if (a_bytes > m_statistics.byteLimit - m_statistics.allocatedBytes - m_statistics.pendingBytes)
    {
        ++m_statistics.rejectionCount;
        return false;
    }
    m_statistics.pendingBytes += a_bytes;
    return true;
}

void MemoryBudget::finish_reservation(std::size_t a_bytes, bool a_success) noexcept
{
    std::lock_guard lock(m_mutex);
    m_statistics.pendingBytes -= a_bytes;
    if (a_success)
    {
        m_statistics.allocatedBytes += a_bytes;
        m_statistics.peakAllocatedBytes = (std::max)(m_statistics.peakAllocatedBytes, m_statistics.allocatedBytes);
        ++m_statistics.allocationCount;
    }
}

void MemoryBudget::release(std::size_t a_bytes) noexcept
{
    std::lock_guard lock(m_mutex);
    m_statistics.allocatedBytes -= a_bytes;
    ++m_statistics.releaseCount;
}

void MemoryBudget::retain_page(std::size_t a_bytes) noexcept
{
    std::lock_guard lock(m_mutex);
    m_statistics.retainedBytes += a_bytes;
}

void MemoryBudget::remove_retained(std::size_t a_bytes, bool a_reused) noexcept
{
    std::lock_guard lock(m_mutex);
    m_statistics.retainedBytes -= a_bytes;
    if (a_reused)
    {
        ++m_statistics.reuseCount;
    }
}
} // namespace cue

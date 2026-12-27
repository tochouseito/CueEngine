#pragma once

#include <cstddef>
#include <limits>
#include <mutex>

namespace cue
{
namespace detail
{
struct MemoryState;
}

/// @brief 複数の Allocator の同時使用量。保持量は確保済みの内数であり、予約量には含まない
struct MemoryBudgetStatistics final
{
    std::size_t byteLimit = (std::numeric_limits<std::size_t>::max)();
    std::size_t pendingBytes = 0;
    std::size_t allocatedBytes = 0;
    std::size_t retainedBytes = 0;
    std::size_t peakAllocatedBytes = 0;
    std::size_t allocationCount = 0;
    std::size_t releaseCount = 0;
    std::size_t reuseCount = 0;
    std::size_t rejectionCount = 0;
};

/// @brief 同じ用途の Allocator が共有する予算。Buffer の最終返却まで生存し、任意 Thread で照会・変更できる
class MemoryBudget final
{
    friend class MemoryAllocator;
    friend class PagePool;
    friend class PageLease;
    friend struct detail::MemoryState;

  public:
    /// @brief 既存の使用量と予約を下回る変更は拒否し、以前の上限を維持する。0 は新規確保を禁止する
    [[nodiscard]] bool set_byte_limit(std::size_t a_limit) noexcept;
    /// @brief 成功済みの確保・返却の累計と現在の量を同じ時点で取得する
    [[nodiscard]] MemoryBudgetStatistics statistics() const noexcept;

  private:
    /// @brief ロックを離して OS に確保を要求する前に、他の予約を含めて上限を検査する
    [[nodiscard]] bool reserve(std::size_t a_bytes) noexcept;
    /// @brief 下位の確保失敗や停止時は予約だけを戻し、累計やピークを増やさない
    void finish_reservation(std::size_t a_bytes, bool a_success) noexcept;
    /// @brief 実際の領域を返したときだけ減算する
    void release(std::size_t a_bytes) noexcept;
    /// @brief 空きページを保持している間も予算には含める
    void retain_page(std::size_t a_bytes) noexcept;
    /// @brief ページの再貸出と停止時の一括回収を区別する
    void remove_retained(std::size_t a_bytes, bool a_reused) noexcept;

    mutable std::mutex m_mutex;
    MemoryBudgetStatistics m_statistics;
};
} // namespace cue

#include <Memory/PagePool.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <optional>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>

namespace
{
constexpr std::size_t k_pageSize = 4096;
constexpr std::size_t k_alignment = 4096;

static_assert(!std::is_copy_constructible_v<cue::PageLease>);
static_assert(std::is_nothrow_move_constructible_v<cue::PageLease>);

#define CUE_PAGE_CHECK(a_expression)                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(a_expression))                                                                                           \
        {                                                                                                              \
            std::fprintf(stderr, "PagePool test line %d: %s\n", __LINE__, #a_expression);                              \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 不正な整列・保持数・容量とページ総容量のオーバーフローを拒否する
int test_invalid_configuration()
{
    auto allocator = cue::MemoryAllocator::create();
    CUE_PAGE_CHECK(allocator.has_value());
    const auto &memory = **allocator.try_value();
    constexpr auto overflowCount = (std::numeric_limits<std::size_t>::max)() / k_pageSize + 1;
    const std::array invalid{
        cue::PagePoolDesc{0, k_alignment, 1, 0},
        cue::PagePoolDesc{k_pageSize, 0, 1, 0},
        cue::PagePoolDesc{k_pageSize, 3, 1, 0},
        cue::PagePoolDesc{k_pageSize, k_alignment, 0, 0},
        cue::PagePoolDesc{k_pageSize, k_alignment, 1, 2},
        cue::PagePoolDesc{k_pageSize, k_alignment, overflowCount, 0},
    };
    for (const auto &desc : invalid)
    {
        auto result = cue::PagePool::create(memory, desc);
        CUE_PAGE_CHECK(!result.has_value());
        CUE_PAGE_CHECK(result.try_error()->category == cue::ErrorCategory::InvalidArgument);
    }
    CUE_PAGE_CHECK(memory.statistics().allocationCount == 0);
    return 0;
}

/// @brief 容量到達後でも返却したページを再利用し、余分な保持は Allocator に返す
int test_reuse_and_retention()
{
    auto allocator = cue::MemoryAllocator::create();
    CUE_PAGE_CHECK(allocator.has_value());
    auto &memory = **allocator.try_value();
    auto created = cue::PagePool::create(memory, {k_pageSize, k_alignment, 2, 1});
    CUE_PAGE_CHECK(created.has_value());
    auto pool = created.take_value();

    auto firstResult = pool->acquire();
    auto secondResult = pool->acquire();
    CUE_PAGE_CHECK(firstResult.has_value() && secondResult.has_value());
    auto first = firstResult.take_value();
    auto second = secondResult.take_value();
    CUE_PAGE_CHECK(first.size() == k_pageSize && first.alignment() >= k_alignment);
    const auto firstAddress = reinterpret_cast<std::uintptr_t>(first.bytes().data());
    const auto secondAddress = reinterpret_cast<std::uintptr_t>(second.bytes().data());
    CUE_PAGE_CHECK(firstAddress != secondAddress && firstAddress % k_alignment == 0);
    CUE_PAGE_CHECK(secondAddress % k_alignment == 0 && !pool->acquire().has_value());
    const auto busy = pool->statistics();
    CUE_PAGE_CHECK(busy.inUsePages == 2 && busy.retainedPages == 0 && busy.peakInUsePages == 2);
    CUE_PAGE_CHECK(busy.inUseBytes == 2 * k_pageSize && busy.peakInUseBytes == busy.inUseBytes);

    first.reset();
    first.reset();
    CUE_PAGE_CHECK(first.bytes().empty() && pool->statistics().retainedBytes == k_pageSize);
    auto fromPool = pool->acquire();
    CUE_PAGE_CHECK(fromPool.has_value());
    auto reused = fromPool.take_value();
    CUE_PAGE_CHECK(reinterpret_cast<std::uintptr_t>(reused.bytes().data()) == firstAddress);
    CUE_PAGE_CHECK(memory.statistics().allocationCount == 2);

    // 保持中の Lease へ移したときは、移動先の元ページだけが先に返却される
    second = std::move(reused);
    CUE_PAGE_CHECK(reused.bytes().empty());
    CUE_PAGE_CHECK(reinterpret_cast<std::uintptr_t>(second.bytes().data()) == firstAddress);
    CUE_PAGE_CHECK(pool->statistics().inUsePages == 1 && pool->statistics().retainedPages == 1);
    second.reset();
    const auto idle = pool->statistics();
    CUE_PAGE_CHECK(idle.inUsePages == 0 && idle.inUseBytes == 0 && idle.retainedPages == 1);
    CUE_PAGE_CHECK(idle.retainedBytes == k_pageSize && idle.peakInUsePages == 2);
    CUE_PAGE_CHECK(memory.statistics().allocatedBytes == k_pageSize);
    pool->shutdown();
    CUE_PAGE_CHECK(pool->statistics().retainedPages == 0 && memory.statistics().allocatedBytes == 0);
    CUE_PAGE_CHECK(!pool->acquire().has_value());
    return 0;
}

/// @brief 停止から Pool と Allocator の破棄をまたいでも貸出中の領域を返却できる
int test_lease_lifetime()
{
    auto allocator = cue::MemoryAllocator::create();
    CUE_PAGE_CHECK(allocator.has_value());
    auto memory = allocator.take_value();
    auto created = cue::PagePool::create(*memory, {k_pageSize, k_alignment, 2, 1});
    CUE_PAGE_CHECK(created.has_value());
    auto pool = created.take_value();
    auto liveResult = pool->acquire();
    auto idleResult = pool->acquire();
    CUE_PAGE_CHECK(liveResult.has_value() && idleResult.has_value());
    auto live = liveResult.take_value();
    auto idle = idleResult.take_value();
    idle.reset();
    live.bytes().front() = std::byte{0x5a};
    const auto liveAddress = live.bytes().data();
    auto moved = std::move(live);
    CUE_PAGE_CHECK(live.bytes().empty());
    CUE_PAGE_CHECK(moved.bytes().data() == liveAddress && pool->statistics().inUsePages == 1);

    pool->shutdown();
    pool->shutdown();
    CUE_PAGE_CHECK(pool->statistics().inUsePages == 1 && pool->statistics().retainedPages == 0);
    CUE_PAGE_CHECK(memory->statistics().allocatedBytes == k_pageSize);
    CUE_PAGE_CHECK(!pool->acquire().has_value());
    pool.reset();
    memory.reset();
    const auto &remaining = moved;
    CUE_PAGE_CHECK(remaining.bytes().front() == std::byte{0x5a});
    moved.reset();
    CUE_PAGE_CHECK(moved.bytes().empty());
    return 0;
}

/// @brief 下位 Allocator の上限に達した後も、解放を挟んで同じ枠へ再試行できる
int test_allocator_failure()
{
    auto allocator = cue::MemoryAllocator::create({k_pageSize});
    CUE_PAGE_CHECK(allocator.has_value());
    auto &memory = **allocator.try_value();
    auto occupiedResult = memory.allocate(k_pageSize);
    CUE_PAGE_CHECK(occupiedResult.has_value());
    auto occupied = occupiedResult.take_value();
    auto created = cue::PagePool::create(memory, {k_pageSize, k_alignment, 1, 0});
    CUE_PAGE_CHECK(created.has_value());
    auto pool = created.take_value();
    CUE_PAGE_CHECK(!pool->acquire().has_value());
    CUE_PAGE_CHECK(pool->statistics().inUsePages == 0 && pool->statistics().peakInUsePages == 0);
    CUE_PAGE_CHECK(memory.statistics().allocatedBytes == k_pageSize);

    occupied.reset();
    auto result = pool->acquire();
    CUE_PAGE_CHECK(result.has_value());
    auto page = result.take_value();
    page.reset();
    CUE_PAGE_CHECK(pool->statistics().inUsePages == 0 && pool->statistics().retainedPages == 0);
    CUE_PAGE_CHECK(memory.statistics().allocatedBytes == 0);
    auto reusedSlot = pool->acquire();
    CUE_PAGE_CHECK(reusedSlot.has_value());
    return 0;
}

/// @brief 別 Thread の同時取得・返却で容量と保持上限を越えないことを確認する
int test_concurrent_acquire_and_return()
{
    constexpr std::size_t workerCount = 8;
    constexpr std::size_t pageCount = 3;
    constexpr std::size_t retention = 2;
    auto allocator = cue::MemoryAllocator::create();
    CUE_PAGE_CHECK(allocator.has_value());
    auto &memory = **allocator.try_value();
    auto created = cue::PagePool::create(memory, {k_pageSize, k_alignment, pageCount, retention});
    CUE_PAGE_CHECK(created.has_value());
    auto pool = created.take_value();

    // 各結果を join まで保持するため、実行順に関わらず全取得が同じ上限を共有する
    std::array<std::optional<cue::PageLease>, workerCount> leases;
    std::array<std::jthread, workerCount> workers;
    for (std::size_t index = 0; index < workerCount; ++index)
    {
        workers[index] = std::jthread([&, index]
        {
            auto result = pool->acquire();
            if (result.has_value())
                leases[index].emplace(result.take_value());
        });
    }
    for (auto &worker : workers)
        worker.join();

    std::size_t granted = 0;
    for (std::size_t index = 0; index < workerCount; ++index)
    {
        if (!leases[index])
            continue;
        ++granted;
        const auto address = leases[index]->bytes().data();
        for (std::size_t earlier = 0; earlier < index; ++earlier)
        {
            if (leases[earlier])
                CUE_PAGE_CHECK(leases[earlier]->bytes().data() != address);
        }
    }
    CUE_PAGE_CHECK(granted == pageCount && pool->statistics().inUsePages == pageCount);
    CUE_PAGE_CHECK(pool->statistics().peakInUseBytes == pageCount * k_pageSize);
    for (std::size_t index = 0; index < workerCount; ++index)
        workers[index] = std::jthread([&, index] { leases[index].reset(); });
    for (auto &worker : workers)
        worker.join();

    const auto idle = pool->statistics();
    CUE_PAGE_CHECK(idle.inUsePages == 0 && idle.retainedPages == retention);
    CUE_PAGE_CHECK(memory.statistics().allocatedBytes == retention * k_pageSize);
    pool.reset();
    CUE_PAGE_CHECK(memory.statistics().allocationCount == 0);
    return 0;
}

/// @brief 並行する各停止呼出しの復帰時点で、再利用待ちの領域が返却済みであることを確認する
int test_concurrent_shutdown()
{
    constexpr std::size_t pageCount = 256;
    constexpr std::size_t workerCount = 4;
    auto allocator = cue::MemoryAllocator::create();
    CUE_PAGE_CHECK(allocator.has_value());
    auto &memory = **allocator.try_value();
    auto created = cue::PagePool::create(memory, {k_pageSize, k_alignment, pageCount, pageCount});
    CUE_PAGE_CHECK(created.has_value());
    auto pool = created.take_value();
    {
        // 全ページを一度借りてから返し、停止時にまとめて解放する領域を準備する
        std::array<cue::PageLease, pageCount> pages;
        for (auto &page : pages)
        {
            auto acquired = pool->acquire();
            CUE_PAGE_CHECK(acquired.has_value());
            page = acquired.take_value();
        }
    }
    CUE_PAGE_CHECK(pool->statistics().retainedPages == pageCount);
    CUE_PAGE_CHECK(memory.statistics().allocatedBytes == pageCount * k_pageSize);

    std::atomic<bool> shouldStart = false;
    std::array<bool, workerCount> released{};
    std::array<std::jthread, workerCount> workers;
    for (std::size_t index = 0; index < workerCount; ++index)
    {
        workers[index] = std::jthread([&, index](std::stop_token a_stop)
        {
            while (!shouldStart)
            {
                if (a_stop.stop_requested())
                    return;
                std::this_thread::yield();
            }
            pool->shutdown();
            released[index] = memory.statistics().allocatedBytes == 0;
        });
    }
    shouldStart = true;
    for (auto &worker : workers)
        worker.join();
    for (const bool wasReleased : released)
        CUE_PAGE_CHECK(wasReleased);
    CUE_PAGE_CHECK(pool->statistics().retainedPages == 0 && !pool->acquire().has_value());
    return 0;
}
} // namespace

/// @brief ページの容量・再利用・所有権の契約を検証する
int main()
{
    for (const auto test : {test_invalid_configuration, test_reuse_and_retention, test_lease_lifetime,
                            test_allocator_failure, test_concurrent_acquire_and_return, test_concurrent_shutdown})
    {
        if (const auto result = test(); result != 0)
            return result;
    }
    return 0;
}

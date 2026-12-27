#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory_resource>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <Memory/MemoryActivity.h>
#include <Memory/MemoryAllocator.h>

namespace
{
static_assert(!std::is_copy_constructible_v<cue::MemoryBuffer>);
static_assert(std::is_nothrow_move_constructible_v<cue::MemoryBuffer>);
static_assert(std::is_nothrow_move_assignable_v<cue::MemoryBuffer>);

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "MemoryAllocatorTests line %d: %s\n", __LINE__, #__VA_ARGS__);                          \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 失敗した要求を数えず、停止後の返却も成功した確保と対応付ける
int test_activity()
{
    auto created = cue::MemoryAllocator::create({64});
    CHECK(created.has_value());
    auto allocator = created.take_value();
    const auto before = cue::memory_activity();
    auto result = allocator->allocate(64);
    CHECK(result.has_value());
    CHECK(!allocator->allocate(1).has_value());
    const auto during = cue::memory_activity();
    allocator.reset();
    result.try_value()->reset();
    const auto after = cue::memory_activity();
#if defined(CUE_TEST_EXPECT_MEMORY_ACTIVITY)
    CHECK(during.allocated - before.allocated == 64 && during.released == before.released);
    CHECK(after.allocated == during.allocated && after.released - before.released == 64);
#else
    CHECK(before.allocated == 0 && before.released == 0);
    CHECK(during.allocated == 0 && during.released == 0);
    CHECK(after.allocated == 0 && after.released == 0);
#endif
    return 0;
}

/// @brief アラインメントと、別 Thread に移した I/O Buffer のアドレスと返却を検証する
int test_buffer_ownership()
{
    auto created = cue::MemoryAllocator::create();
    CHECK(created.has_value());
    auto allocator = created.take_value();
    auto empty = allocator->allocate(0);
    CHECK(empty.has_value() && empty.try_value()->bytes().empty() && empty.try_value()->alignment() == 0);
    CHECK(!allocator->allocate(1, 0).has_value() && !allocator->allocate(0, 3).has_value());
    CHECK(allocator->statistics().allocatedBytes == 0);

    auto allocation = allocator->allocate(128, 4096);
    CHECK(allocation.has_value());
    auto buffer = allocation.take_value();
    const auto *address = buffer.bytes().data();
    CHECK(reinterpret_cast<std::uintptr_t>(address) % 4096 == 0);
    CHECK(buffer.size() == 128 && buffer.alignment() >= 4096);
    buffer.bytes()[42] = std::byte{0xad};
    CHECK(std::as_const(buffer).bytes()[42] == std::byte{0xad});
    CHECK(allocator->statistics().allocatedBytes == 128 && allocator->statistics().allocationCount == 1);

    // 停止後も I/O が借用した領域は残る。完了を模擬する Thread へ Owner を移して返却する
    allocator->shutdown();
    CHECK(!allocator->allocate(8).has_value() && allocator->statistics().allocatedBytes == 128);
    bool wasStable = false;
    std::jthread completing([owned = std::move(buffer), address, &wasStable]() mutable
    {
        wasStable = owned.bytes().data() == address && owned.bytes()[42] == std::byte{0xad};
        owned.reset();
        owned.reset();
    });
    CHECK(buffer.bytes().empty());
    completing.join();
    CHECK(wasStable && allocator->statistics().allocatedBytes == 0 && allocator->statistics().allocationCount == 0 &&
          allocator->statistics().peakAllocatedBytes == 128);
    return 0;
}

/// @brief 再確保の成功ではデータとアラインメントを保ち、失敗では元の領域を保つ
int test_reallocation()
{
    auto created = cue::MemoryAllocator::create({768});
    auto otherCreated = cue::MemoryAllocator::create();
    CHECK(created.has_value() && otherCreated.has_value());
    auto allocator = created.take_value();
    auto other = otherCreated.take_value();
    // 上限で拒否されない確保も、アドレス空間全体の要求なら基盤側で失敗する
    auto impossible = other->allocate((std::numeric_limits<std::size_t>::max)());
    CHECK(!impossible.has_value() && impossible.try_error()->operation == "MemoryAllocator.allocation");
    CHECK(other->statistics().allocatedBytes == 0 && other->allocate(1).has_value());
    auto allocation = allocator->allocate(128, 64);
    CHECK(allocation.has_value());
    auto buffer = allocation.take_value();
    for (std::size_t index = 0; index < buffer.size(); ++index)
    {
        buffer.bytes()[index] = static_cast<std::byte>(index);
    }

    CHECK(!other->reallocate(buffer, 0).has_value() && buffer.size() == 128);
    CHECK(allocator->reallocate(buffer, 256).has_value());
    CHECK(buffer.size() == 256 && reinterpret_cast<std::uintptr_t>(buffer.bytes().data()) % 64 == 0);
    for (std::size_t index = 0; index < 128; ++index)
    {
        CHECK(buffer.bytes()[index] == static_cast<std::byte>(index));
    }
    const auto *grown = buffer.bytes().data();
    CHECK(!allocator->reallocate(buffer, 600).has_value());
    CHECK(!allocator->allocate((std::numeric_limits<std::size_t>::max)()).has_value());
    CHECK(buffer.bytes().data() == grown && buffer.size() == 256 && buffer.bytes()[127] == std::byte{127});
    CHECK(allocator->statistics().allocatedBytes == 256 && allocator->statistics().peakAllocatedBytes == 384);

    CHECK(allocator->reallocate(buffer, 16).has_value() && buffer.size() == 16 && buffer.bytes()[15] == std::byte{15});
    CHECK(allocator->reallocate(buffer, 0).has_value() && buffer.bytes().empty());
    CHECK(allocator->reallocate(buffer, 32).has_value() && buffer.size() == 32);
    CHECK(allocator->statistics().allocatedBytes == 32 && allocator->statistics().allocationCount == 1);

    allocator.reset();
    // 確保元の破棄後も、最後の要求が所有する Buffer を I/O 完了まで使える
    buffer.bytes()[0] = std::byte{0xf1};
    CHECK(buffer.bytes()[0] == std::byte{0xf1});
    buffer.reset();
    return 0;
}

/// @brief 並行する確保にも一つの上限を適用し、返却後に再び確保できることを検証する
int test_concurrent_budget()
{
    auto created = cue::MemoryAllocator::create({256});
    CHECK(created.has_value());
    auto allocator = created.take_value();
    std::array<cue::MemoryBuffer, 8> owned;
    {
        std::array<std::jthread, owned.size()> callers;
        for (std::size_t index = 0; index < callers.size(); ++index)
        {
            callers[index] = std::jthread([&, index]()
            {
                auto buffer = allocator->allocate(128);
                if (buffer.has_value())
                {
                    owned[index] = buffer.take_value();
                }
            });
        }
    }
    CHECK(allocator->statistics().allocatedBytes == 256 && allocator->statistics().allocationCount == 2);
    for (auto &buffer : owned)
    {
        buffer.reset();
    }
    CHECK(allocator->statistics().allocatedBytes == 0 && allocator->statistics().allocationCount == 0);
    CHECK(allocator->allocate(256).has_value());
    return 0;
}
/// @brief PMR Container と MemoryBuffer が同じ上限を共有し、停止後にも返却できることを確認する
int test_container_resource()
{
    struct alignas(64) Value final
    {
        int number = 0;
    };

    auto created = cue::MemoryAllocator::create({256});
    CHECK(created.has_value());
    auto allocator = created.take_value();
    auto buffer = allocator->allocate(32);
    CHECK(buffer.has_value());
    {
        std::pmr::vector<Value> values(allocator->resource());
        const auto emptyUsage = allocator->statistics();
        values.reserve(1);
        values.emplace_back().number = 42;
        CHECK(reinterpret_cast<std::uintptr_t>(values.data()) % alignof(Value) == 0);
        // Debug STL が空の Container に確保する管理領域も同じ予算に含まれる
        const auto occupied = emptyUsage.allocatedBytes + values.capacity() * sizeof(Value);
        CHECK(allocator->statistics().allocatedBytes == occupied &&
              allocator->statistics().allocationCount == emptyUsage.allocationCount + 1);

        bool rejected = false;
        try
        {
            values.reserve(4);
        }
        catch (const std::bad_alloc &)
        {
            rejected = true;
        }
        CHECK(rejected && values.size() == 1 && values.front().number == 42);
        CHECK(allocator->statistics().allocatedBytes == occupied);

        auto *empty = allocator->resource()->allocate(0);
        CHECK(allocator->statistics().allocatedBytes == occupied + 1);
        allocator->shutdown();
        allocator->resource()->deallocate(empty, 0);
        CHECK(allocator->statistics().allocatedBytes == occupied);
    }
    CHECK(allocator->statistics().allocatedBytes == 32);
    buffer.try_value()->reset();
    CHECK(allocator->statistics().allocatedBytes == 0 && allocator->statistics().allocationCount == 0);
    return 0;
}
} // namespace

/// @brief CPU の確保、所有、返却を Platform 実装なしで検証する
int main()
{
    for (const auto test :
         {test_activity, test_buffer_ownership, test_reallocation, test_concurrent_budget, test_container_resource})
    {
        if (const auto result = test(); result != 0)
        {
            return result;
        }
    }
    return 0;
}

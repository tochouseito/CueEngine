#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <thread>
#include <utility>
#include <vector>

#include <Foundation/CpuMemory.h>
#include <Runtime/World.h>

namespace
{
using cue::cpu_memory_statistics;
using cue::CpuMemoryUse;
using cue::create_cpu_allocator;
using cue::set_cpu_memory_limit;

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "CpuBudgetTests line %d: %s\n", __LINE__, #__VA_ARGS__);                              \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief PMR と複数の所有元が同じ上限を守り、非同期の最終返却まで使用量を保持する
int test_shared_budget()
{
    constexpr auto use = CpuMemoryUse::Asset;
    CHECK(set_cpu_memory_limit(use, 96).has_value());
    auto first = create_cpu_allocator(use);
    auto second = create_cpu_allocator(use);
    CHECK(first.has_value() && second.has_value());
    auto left = first.take_value();
    auto right = second.take_value();
    auto request = left->allocate(64);
    CHECK(request.has_value());
    auto data = request.take_value();
    data.bytes().front() = std::byte{42};
    CHECK(!left->reallocate(data, 65).has_value());
    CHECK(data.size() == 64 && data.bytes().front() == std::byte{42});
    CHECK(!set_cpu_memory_limit(use, 63).has_value());
    CHECK(cpu_memory_statistics(use).byteLimit == 96);
    auto *resource = cue::cpu_memory_resource(use);
    auto *scratch = resource->allocate(32);
    CHECK(!right->allocate(1).has_value());
    bool rejected = false;
    try
    {
        auto *unexpected = resource->allocate(1);
        resource->deallocate(unexpected, 1);
    }
    catch (const std::bad_alloc &)
    {
        rejected = true;
    }
    CHECK(rejected);
    left.reset();
    CHECK(cpu_memory_statistics(use).allocatedBytes == 96);
    CHECK(cpu_memory_statistics(use).rejectionCount == 3);
    CHECK(cpu_memory_statistics(use).peakAllocatedBytes == 96);
    CHECK(cpu_memory_statistics(use).allocationCount == 2);
    auto other = create_cpu_allocator(CpuMemoryUse::Render);
    CHECK(other.has_value() && (*other.try_value())->allocate(32).has_value());
    resource->deallocate(scratch, 32);
    CHECK(cpu_memory_statistics(use).allocatedBytes == 64);
    std::jthread worker([held = std::move(data)]() mutable { held.reset(); });
    worker.join();
    CHECK(right->allocate(96).has_value());
    const auto after = cpu_memory_statistics(use);
    CHECK(after.allocatedBytes == 0 && after.pendingBytes == 0 && after.retainedBytes == 0);
    CHECK(after.releaseCount == after.allocationCount && after.allocationCount == 3);
    return 0;
}

/// @brief 貸出中のページ・再利用待ち・回収後を区別し、途中の予算不足から復帰できる
int test_reuse()
{
    constexpr auto use = CpuMemoryUse::Frame;
    CHECK(set_cpu_memory_limit(use, 4096).has_value());
    for (int iteration = 0; iteration < 50; ++iteration)
    {
        {
            cue::CpuScratch frame(use);
            std::pmr::vector<int> values(frame.resource());
            values.resize(20, iteration);
            CHECK(values.back() == iteration);
            CHECK(cpu_memory_statistics(use).allocatedBytes == 4096);
            CHECK(cpu_memory_statistics(use).retainedBytes == 0);
            bool rejected = false;
            try
            {
                cue::CpuScratch nested(use);
            }
            catch (const std::bad_alloc &)
            {
                rejected = true;
            }
            CHECK(rejected);
        }
        const auto returned = cpu_memory_statistics(use);
        CHECK(returned.allocatedBytes == returned.retainedBytes && returned.retainedBytes == 4096);
        CHECK(returned.allocationCount == 1 && returned.reuseCount == static_cast<std::size_t>(iteration));
    }
    {
        cue::CpuScratch running(use);
        cue::trim_cpu_memory(use);
        CHECK(cpu_memory_statistics(use).allocatedBytes == 4096);
        CHECK(cpu_memory_statistics(use).retainedBytes == 0);
    }
    CHECK(cpu_memory_statistics(use).allocatedBytes == 0);
    CHECK(set_cpu_memory_limit(use, 32768).has_value());
    {
        cue::CpuScratch frame(use);
        auto *block = frame.resource()->allocate(8192);
        CHECK(cpu_memory_statistics(use).allocatedBytes >= 4096 + 8192);
        frame.resource()->deallocate(block, 8192);
    }
    CHECK(cpu_memory_statistics(use).allocatedBytes == 4096);
    cue::trim_cpu_memory(use);
    CHECK(cpu_memory_statistics(use).allocatedBytes == 0);
    CHECK(!cue::configure_cpu_scratch(use, {0, 2}).has_value());
    CHECK(cue::configure_cpu_scratch(use, {1024, 1}).has_value());
    {
        cue::CpuScratch page(use);
        CHECK(cue::configure_cpu_scratch(use, {0, 0}).has_value());
        cue::CpuScratch direct(use);
        auto *block = direct.resource()->allocate(32);
        CHECK(cpu_memory_statistics(use).allocatedBytes == 1024 + 32);
        direct.resource()->deallocate(block, 32);
    }
    CHECK(cpu_memory_statistics(use).allocatedBytes == 0);
    return 0;
}

/// @brief 並列予約が同じ予算を超えないことを、解放前に全 Thread の確保を完了させて検査する
int test_parallel()
{
    constexpr auto use = CpuMemoryUse::Job;
    CHECK(set_cpu_memory_limit(use, 256).has_value());
    std::array<cue::MemoryBuffer, 16> held;
    std::array<std::jthread, 16> workers;
    for (std::size_t index = 0; index < workers.size(); ++index)
    {
        workers[index] = std::jthread(
            [&, index]
            {
                auto allocator = create_cpu_allocator(use);
                if (allocator.has_value())
                {
                    auto bytes = (*allocator.try_value())->allocate(64);
                    if (bytes.has_value())
                    {
                        held[index] = bytes.take_value();
                    }
                }
            });
    }
    for (auto &worker : workers)
    {
        worker.join();
    }
    const auto full = cpu_memory_statistics(use);
    CHECK(full.allocatedBytes == 256 && full.peakAllocatedBytes == 256 && full.pendingBytes == 0);
    CHECK(full.allocationCount == 4 && full.rejectionCount == 12);
    held = {};
    CHECK(cpu_memory_statistics(use).allocatedBytes == 0);
    return 0;
}

/// @brief 実際の World と ECS を繰り返し生成して同じ Scene を作り、破棄後の残量を検査する
int test_world()
{
    constexpr auto use = CpuMemoryUse::World;
    const auto initial = cpu_memory_statistics(use);
    for (int cycle = 0; cycle < 10; ++cycle)
    {
        auto created = cue::World::create();
        CHECK(created.has_value());
        auto world = created.take_value();
        auto scene = world->create_scene_instance("RotateCube.scene");
        CHECK(scene.has_value());
        auto entity = world->create_entity(*scene.try_value(), "cube", "Cube");
        CHECK(entity.has_value());
        CHECK(cpu_memory_statistics(use).allocatedBytes > initial.allocatedBytes);
        CHECK(world->destroy_scene_instance(*scene.try_value()).has_value());
        CHECK(world->shutdown().has_value());
        world.reset();
        const auto after = cpu_memory_statistics(use);
        CHECK(after.allocatedBytes == initial.allocatedBytes && after.pendingBytes == 0);
        CHECK(after.allocationCount == after.releaseCount);
    }
    return 0;
}
} // namespace

/// @brief 不正な用途、並行する所有元、ページの回収、World の実際の寿命を順に検査する
int main()
{
    CHECK(!create_cpu_allocator(CpuMemoryUse::Count).has_value());
    CHECK(!set_cpu_memory_limit(CpuMemoryUse::Count, 0).has_value());
    CHECK(test_shared_budget() == 0);
    CHECK(test_reuse() == 0);
    CHECK(test_parallel() == 0);
    CHECK(test_world() == 0);
    return 0;
}

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include <tracy/Tracy.hpp>

#include <Foundation/CpuMemory.h>
#include <Jobs/JobSystem.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Profiler/TracyProfiling.h>
#include <Profiler/TransferTrace.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

namespace
{
using namespace std::chrono_literals;
using clockType = std::chrono::steady_clock;
constexpr std::size_t k_entities = 1024;
constexpr std::size_t k_warmup = 120;
constexpr std::size_t k_samples = 600;
constexpr auto k_frame = cue::CpuMemoryUse::Frame;

/// @brief 同一の World と Query を使い、処理結果を浮動小数点の厳密比較で検証する
class MoveObjects final : public cue::WorldQuerySystem<cue::TransformComponent>
{
    /// @brief 更新ごとに 1 ずつ進み、欠落した Job があれば最終位置から検出できる
    cue::Result<void> update_entity(cue::EntityHandle, const cue::WorldUpdateContext &, cue::WorldCommandBuffer &,
                                    cue::TransformComponent &a_transform) const override
    {
        auto local = a_transform.local();
        local.position.x += 1.0f;
        return a_transform.set_local(local);
    }
};

/// @brief 計測途中の失敗を正常な短い標本に混ぜない
template <typename T> T require(cue::Result<T> a_result)
{
    if (const auto *error = a_result.try_error())
    {
        throw std::runtime_error(error->operation);
    }
    return a_result.take_value();
}

/// @brief 戻り値がない操作も失敗原因を保持する
void require(const cue::Result<void> &a_result)
{
    if (const auto *error = a_result.try_error())
    {
        throw std::runtime_error(error->operation);
    }
}

/// @brief 入力条件を固定し、各試行を別のプロセスで開始してピークと最終残量を独立させる
void measure(bool a_paged)
{
    require(cue::configure_cpu_scratch(k_frame, a_paged ? cue::CpuScratchSettings{} : cue::CpuScratchSettings{0, 0}));
    auto services = require(cue::create_windows_thread_services());
    auto jobs = require(cue::JobSystem::create({4}, *services.threadFactory, *services.waiter));
    auto world = require(cue::World::create());
    const auto scene = require(world->create_scene_instance("BudgetBenchmark"));
    std::array<cue::EntityHandle, k_entities> entities{};
    for (std::size_t i = 0; i < k_entities; ++i)
    {
        const auto handle = require(world->create_entity(scene, std::to_string(i), "Cube"));
        require(world->add_component<cue::TransformComponent>(handle));
        entities[i] = handle;
    }
    require(world->add_system(std::make_unique<MoveObjects>()));
    require(world->initialize());
    for (std::size_t tick = 0; tick < k_warmup; ++tick)
    {
        require(world->update(16666667ns, *jobs));
    }

    std::fputs("READY\n", stderr);
    const auto deadline = clockType::now() + 30s;
    while (!cue::tracy_is_connected() && clockType::now() < deadline)
    {
        std::this_thread::sleep_for(5ms);
    }
    if (!cue::tracy_is_connected())
    {
        throw std::runtime_error("TracyX connection timeout");
    }
    std::array<std::int64_t, k_samples> times{};
    const auto before = cue::cpu_memory_statistics(k_frame);
    for (std::size_t tick = 0; tick < k_samples; ++tick)
    {
        {
            ZoneNamedN(frame, "CpuBudget.WorldUpdate", true);
            const auto start = clockType::now();
            require(world->update(16666667ns, *jobs));
            times[tick] = std::chrono::duration_cast<std::chrono::nanoseconds>(clockType::now() - start).count();
        }
        cue::trace_frame_activity(tick);
        FrameMark;
    }
    const auto after = cue::cpu_memory_statistics(k_frame);
    for (const auto entity : entities)
    {
        const auto *component = require(world->get_component<cue::TransformComponent>(entity));
        if (component->local().position.x != static_cast<float>(k_samples + k_warmup))
        {
            throw std::runtime_error("Transform mismatch");
        }
    }
    require(world->shutdown());
    world.reset();
    require(jobs->shutdown());
    jobs.reset();
    cue::trim_cpu_memory(k_frame);
    const auto final = cue::cpu_memory_statistics(k_frame);
    if (final.allocatedBytes || final.pendingBytes || final.allocationCount != final.releaseCount ||
        after.allocatedBytes != after.retainedBytes || after.rejectionCount || !cue::tracy_is_connected())
    {
        throw std::runtime_error("Capture or memory accounting failed");
    }

    // 時間集計・出力・照合は計測区間に含めない。中央値は中央 2 件の平均、p95 は nearest rank
    std::ranges::sort(times);
    char summary[320]{};
    const auto size = std::snprintf(
        summary, sizeof(summary),
        "CueCpuProbe1 mode=%s entities=%zu frames=%zu allocations=%zu reuse=%zu peak=%zu retained=%zu final=%zu "
        "median_ns=%.1f p95_ns=%lld",
        a_paged ? "paged" : "direct", k_entities, k_samples, after.allocationCount - before.allocationCount,
        after.reuseCount - before.reuseCount, after.peakAllocatedBytes, after.retainedBytes, final.allocatedBytes,
        (times[k_samples / 2 - 1] + times[k_samples / 2]) * 0.5,
        static_cast<long long>(times[(k_samples * 95 + 99) / 100 - 1]));
    if (size <= 0 || static_cast<std::size_t>(size) >= sizeof(summary))
    {
        throw std::runtime_error("Summary overflow");
    }
#if defined(CUE_ENABLE_TRACYX)
    cue::trace_tracy_graph({summary, static_cast<std::size_t>(size)});
#endif
    std::puts(summary);
    std::this_thread::sleep_for(300ms);
}
} // namespace

/// @brief Development 版で直接確保またはページ再利用の一条件を計測する
int main(int a_count, char **a_arguments)
{
    const auto mode = a_count == 2 ? std::string_view(a_arguments[1]) : std::string_view{};
    if (mode != "--direct" && mode != "--paged")
    {
        std::fputs("Usage: CueCpuBudgetTimingProbe --direct|--paged\n", stderr);
        return 2;
    }
    try
    {
        measure(mode == "--paged");
        return 0;
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}

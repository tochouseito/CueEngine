#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <Windows.h>
#include <psapi.h>

#include <tracy/Tracy.hpp>

#include <CueRuntime/ManagedObjects.h>
#include <CueRuntime/ManagedState.h>
#include <Memory/MemoryBudget.h>

namespace
{
using namespace std::chrono_literals;
#if defined(CUE_MANAGED_OBJECT_PROBE)
// 生成コードのクラスと同じ構造で M26 の State と同数の参照を保持する
struct Record final
{
    double value{};
    cue::ManagedHandle<Record> next;
    cue::ManagedHandle<Record> other;

    /// @brief 循環の両方の枝を調べる
    void trace(const auto &a_mark) const noexcept
    {
        cue::trace_managed(a_mark, next);
        cue::trace_managed(a_mark, other);
    }
};
using reference = cue::ManagedHandle<Record>;
using heapType = cue::ManagedObjectHeap<Record>;

struct Roots final
{
    const std::array<reference, 1> &values;

    /// @brief コールバックより長く生存するフィールドを借用する
    Roots(const std::array<reference, 1> &a_values) noexcept : values(a_values)
    {
    }

    /// @brief 回収時にフィールドの最終値を読む
    void operator()(const auto &a_mark) const noexcept
    {
        cue::trace_managed(a_mark, values.front());
    }
};
using scope = heapType::Callback<Roots>;

/// @brief 型付き参照を生成する
reference create_record(heapType &a_heap, double a_value = 0.0)
{
    return a_heap.create<Record>(Record{a_value});
}
#else
using reference = cue::ManagedRef;
using heapType = cue::ManagedStateHeap;
using scope = heapType::Scope;

/// @brief 同一負荷を M26 の State で生成する
reference create_record(heapType &a_heap, double a_value = 0.0)
{
    return a_heap.create(a_value);
}
#endif

struct Scenario final
{
    const char *name;
    const char *pause;
    const char *update;
    const char *memory;
    std::size_t heaps;
    std::size_t initialGarbage;
    std::size_t survivors;
    std::size_t temporary;
    int samples;
    bool disabling = false;
};

// Sparse は最後の Slot に生存値を残し、単に末尾だけを返す実装との差を観測する
constexpr std::array k_cases{
    Scenario{"Short", "GC.Short", "Update.Short", "Pages.Short", 1, 0, 0, 1024, 600},
    Scenario{"Live", "GC.Live", "Update.Live", "Pages.Live", 1, 0, 16384, 32, 600},
    Scenario{"Burst", "GC.Burst", "Update.Burst", "Pages.Burst", 1, 0, 0, 65536, 60},
    Scenario{"Sparse", "GC.Sparse", "Update.Sparse", "Pages.Sparse", 1, 65536, 1, 32, 600},
    Scenario{"Idle16", "GC.Idle16", "Update.Idle16", "Pages.Idle16", 1, 65536, 1, 0, 60},
    Scenario{"Many", "GC.Many", "Update.Many", "Pages.Many", 1000, 0, 1, 4, 300},
    Scenario{"Disable", "GC.Disable", "Update.Disable", "Pages.Disable", 1, 0, 1, 65536, 16, true}};

struct Script final
{
    /// @brief 実際の生成コードと同様に Heap とフィールドをインスタンスごとに持つ
    explicit Script(const std::shared_ptr<cue::MemoryBudget> &a_budget)
        : heap(cue::MemoryAllocatorDesc{.budget = a_budget})
    {
    }
    heapType heap;
    std::array<reference, 1> roots;
    std::optional<scope> callback;
};

/// @brief 互いを参照する二つの値を作り、コールバックから抜けた時点で到達不能にする
void make_cycles(heapType &a_heap, std::size_t a_count)
{
    for (std::size_t i = 0; i < a_count; i += 2)
    {
        const auto first = create_record(a_heap);
        const auto second = create_record(a_heap);
        a_heap.get(first).next = second;
        a_heap.get(second).next = first;
    }
}

/// @brief 生存値は一つの循環リストにして、ルートの先まで追跡できるか確認する
void prepare(Script &a_script, const Scenario &a_case)
{
    make_cycles(a_script.heap, a_case.initialGarbage);
    if (a_case.survivors != 0)
    {
        auto &root = a_script.roots.front();
        root = create_record(a_script.heap, 1.0);
        auto tail = root;
        for (std::size_t i = 1; i < a_case.survivors; ++i)
        {
            auto next = create_record(a_script.heap);
            a_script.heap.get(tail).next = next;
            tail = std::move(next);
        }
        a_script.heap.get(tail).next = root;
    }
}

/// @brief 一括無効化試験と同数の自己参照を作る。個々の State に計時コストを載せず段階別にまとめる
template <bool Reuse> void measure_creation()
{
    constexpr std::size_t k_workers = 512;
    constexpr std::size_t k_temporaries = 512;
    std::vector<std::unique_ptr<Script>> scripts;
    for (std::size_t i = 0; i < k_workers; ++i)
    {
        auto &script = *scripts.emplace_back(std::make_unique<Script>(nullptr));
        scope initial(script.heap, script.roots);
        script.roots.front() = create_record(script.heap, 42.0);
    }
    cue::ManagedPageQueue queue;
    std::array<reference, k_temporaries> refs{};
    for (int tick = -1; tick < 12; ++tick)
    {
        ZoneNamedN(batch, Reuse ? "State.Reuse" : "State.Cold", tick >= 0);
        // 回収の計時に空き Page の返却を含めない。再利用条件では次の Scope でそのまま使う
        queue.begin_update(0);
        for (auto &script : scripts)
        {
            auto &heap = script->heap;
            script->callback.emplace(heap, script->roots, true, &queue);
            {
                ZoneNamedN(create, "State.Create", tick >= 0);
                for (auto &ref : refs)
                {
                    ref = create_record(heap);
                }
            }
            {
                ZoneNamedN(link, "State.Link", tick >= 0);
                for (const auto &ref : refs)
                {
                    heap.get(ref).next = ref;
                    heap.references_changed();
                }
            }
            {
                ZoneNamedN(drop, "State.DropLocal", tick >= 0);
                refs.fill({});
            }
            {
                ZoneNamedN(collect, "State.Collect", tick >= 0);
                script->callback.reset();
            }
            if (heap.count() != 1 || heap.get(script->roots.front()).value != 42.0)
            {
                throw std::runtime_error("Invalid State survivor");
            }
        }
        if constexpr (!Reuse)
        {
            ZoneNamedN(release, "State.Release", tick >= 0);
            queue.begin_update((std::numeric_limits<std::size_t>::max)());
        }
    }
}

/// @brief 参照型の生成と回収を別々に計測する。Many は独立した千個の GC を連続で実行した合計
template <std::size_t Index> void measure()
{
    constexpr auto test = k_cases[Index];
    auto budget = std::make_shared<cue::MemoryBudget>();
    std::vector<std::unique_ptr<Script>> scripts;
    TracyPlotConfig(test.memory, tracy::PlotFormatType::Memory, true, true, 0);
    const auto plot = [&]() { TracyPlot(test.memory, static_cast<std::int64_t>(budget->statistics().allocatedBytes)); };
    for (std::size_t i = 0; i < test.heaps; ++i)
    {
        auto &script = scripts.emplace_back(std::make_unique<Script>(budget));
        script->callback.emplace(script->heap, script->roots);
        prepare(*script, test);
        if (i + 1 == test.heaps)
        {
            plot();
        }
    }
    // 初期シーンでの大量破棄は通常の更新とは別に残す
    if constexpr (test.initialGarbage != 0)
    {
        ZoneScopedN("GC.InitialBurst");
        scripts.front()->callback.reset();
    }
    else
    {
        for (const auto &script : scripts)
        {
            script->callback.reset();
        }
    }
    const auto initial = budget->statistics();
    // 一過性の負荷では最初の返却も計測に含める。定常系のみ 12 回の準備を行う
    for (int tick = test.initialGarbage ? 0 : -12; tick < test.samples; ++tick)
    {
        {
            ZoneNamedN(update, k_cases[Index].update, tick >= 0);
            for (const auto &script : scripts)
            {
                script->callback.emplace(script->heap, script->roots, test.disabling);
                make_cycles(script->heap, test.temporary);
            }
            if (tick == -12)
            {
                plot();
            }
            {
                // 最外周の Scope 終了だけを測る。タイマーと集計、ログ、検証はここに含めない
                ZoneNamedN(pause, k_cases[Index].pause, tick >= 0);
                for (const auto &script : scripts)
                {
                    script->callback.reset();
                    if constexpr (test.temporary == 0)
                    {
                        // 変更のない単発コールバックは計時分解能を下回るため 16 回の合計を記録する
                        for (int extra = 1; extra < 16; ++extra)
                        {
                            script->callback.emplace(script->heap, script->roots);
                            script->callback.reset();
                        }
                    }
                }
            }
        }
        for (const auto &script : scripts)
        {
            if (script->heap.count() != test.survivors ||
                (test.survivors && script->heap.get(script->roots.front()).value != 1.0))
            {
                throw std::runtime_error("Unexpected reachable state");
            }
        }
        plot();
        FrameMark;
    }
    const auto end = budget->statistics();
    // 計測用プロセスには TracyX と標準コンテナの管理領域も含まれる。ヒープの Page 数とは分けて記録する
    PROCESS_MEMORY_COUNTERS counters{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
    {
        throw std::runtime_error("Working set query failed");
    }
    TracyPlot("Process.PeakWorkingSet", static_cast<std::int64_t>(counters.PeakWorkingSetSize));
    {
        ZoneScopedN("GC.Destroy");
        scripts.clear();
    }
    plot();
    const auto final = budget->statistics();
    if (final.allocatedBytes || final.retainedBytes || final.pendingBytes || final.rejectionCount ||
        final.allocationCount != final.releaseCount || !TracyIsConnected)
    {
        throw std::runtime_error("Leak, budget mismatch or lost connection");
    }
    std::printf("%s %d %zu %zu %zu %zu %zu %zu %zu\n", test.name, test.samples, initial.allocatedBytes,
                end.peakAllocatedBytes, end.allocatedBytes, end.retainedBytes, final.allocatedBytes,
                end.allocationCount, counters.PeakWorkingSetSize);
}
} // namespace

/// @brief 先にローカルの TracyX 接続を確認し、計測の欠けた試行は失敗として扱う
int main()
{
    std::puts("READY");
    std::fflush(stdout);
    const auto deadline = std::chrono::steady_clock::now() + 25s;
    while (!TracyIsConnected && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(5ms);
    }
    if (!TracyIsConnected)
    {
        return 1;
    }
    try
    {
        []<std::size_t... I>(std::index_sequence<I...>)
        { (measure<I>(), ...); }(std::make_index_sequence<k_cases.size()>{});
        measure_creation<false>();
        measure_creation<true>();
    }
    catch (const cue::Error &error)
    {
        std::fprintf(stderr, "%s\n", error.operation.c_str());
        return 2;
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "%s\n", error.what());
        return 3;
    }
    std::this_thread::sleep_for(300ms);
    return 0;
}

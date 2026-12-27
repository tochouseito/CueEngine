#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <thread>

#include <tracy/Tracy.hpp>

#include <CueRuntime/ManagedCollections.h>
#include <Profiler/ScriptTrace.h>
#include <Script/CallFrame.h>

namespace
{
using namespace std::chrono_literals;
using buffer = cue::ManagedArray<std::int32_t>;
using heap = cue::ManagedObjectHeap<buffer>;

struct Totals final
{
    std::uint64_t bytes = 0;
    std::uint64_t reclaimed = 0;
    std::uint64_t ends = 0;
};

/// @brief Engine と同じ記録先を利用し、送信した数値は終了時に独立して照合する
void CUE_SCRIPT_CALL profile(void *a_context, CueScriptProfileZone *a_zone, std::uint32_t a_begin) noexcept
{
    cue::profile_script_zone(*a_zone, a_begin != 0, a_zone->instance == 1 ? "instance.A" : "instance.B");
    if (!a_begin)
    {
        auto &totals = *static_cast<Totals *>(a_context);
        const std::string_view name(a_zone->name.data, a_zone->name.size);
        if (name.starts_with("GC."))
        {
            totals.reclaimed += a_zone->value;
        }
        else
        {
            totals.bytes += a_zone->value;
        }
        ++totals.ends;
    }
}

/// @brief 生成した Update と同じ順に、区間、Heap、回収直前のガードを保持する
void update(heap &a_heap, const CueScriptEngineApi &a_api, std::uint32_t a_script)
{
    cue::ScriptCallFrame frame(&a_api, a_script, a_script == 1 ? "test.A.Update" : "test.B.Update",
                               a_script == 1 ? "A.cs" : "B.cs", 10);
    auto trace = frame.track(a_script == 1 ? "GC.test.A" : "GC.test.B", a_heap);
    auto scope = a_heap.scope([](const auto &) noexcept {});
    auto before = trace.before_collection();
    auto temporary = a_heap.create<buffer>(a_script * 256);
    a_heap.edit(temporary).set(0, 1);
}

/// @brief 同じ処理で計測フックだけを無効にした場合と交互に測定する
template <bool Enabled> void batch(CueScriptEngineApi &a_api, heap &a_first, heap &a_second)
{
    a_api.script_profile = Enabled ? profile : nullptr;
    ZoneNamedN(measure, Enabled ? "Profile.Enabled" : "Profile.Disabled", true);
    for (int index = 0; index < 100; ++index)
    {
        update(a_first, a_api, 1);
        update(a_second, a_api, 2);
    }
}
} // namespace

/// @brief 接続中に 2 種類の Script を同じ回数だけ実行する。欠落や未回収があれば失敗する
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
    Totals totals;
    CueScriptEngineApi api{};
    api.structSize = sizeof(api);
    api.context = &totals;
    heap first;
    heap second;
    // 最初のページを両方に確保して、要素領域の増分だけを比較する
    update(first, api, 1);
    update(second, api, 2);
    constexpr int k_samples = 120;
    for (int tick = 0; tick < k_samples; ++tick)
    {
        if (tick % 2)
        {
            batch<true>(api, first, second);
            batch<false>(api, first, second);
        }
        else
        {
            batch<false>(api, first, second);
            batch<true>(api, first, second);
        }
    }
    std::printf("bytes=%llu reclaimed=%llu events=%llu\n", totals.bytes, totals.reclaimed, totals.ends);
    std::this_thread::sleep_for(300ms);
    return !TracyIsConnected || first.count() || second.count() || totals.bytes != k_samples * 100 * (1024 + 2048) ||
                   totals.reclaimed != k_samples * 200 || totals.ends != k_samples * 400
               ? 2
               : 0;
}

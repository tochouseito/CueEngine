#include <EditorHost/EditorHost.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <optional>
#include <string_view>
#include <utility>

#include <Windows.h>

namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

/// @brief Warmup 終端と計測終端でだけ累計を読み、直近 120 件からの外挿を避ける
struct Snapshot final
{
    Clock::time_point time;
    std::uint64_t cpuTicks = 0;
    std::uint64_t frames = 0;
    cue::FrameTimingInfo frame;
    cue::MainFrameGraphPerformance graph;
    cue::ImGuiTimingInfo ui;
};

/// @brief Kernel と User の合計を 100 ns 単位で取得する
bool capture(cue::EditorHost &a_host, Snapshot &a_sample)
{
    a_sample.time = Clock::now();
    FILETIME created{}, exited{}, kernel{}, user{};
    auto progress = a_host.frame_progress();
    auto frame = a_host.frame_timing_info();
    auto graph = a_host.graph_performance();
    auto ui = a_host.ui_timing_info();
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) || !progress.has_value() ||
        !frame.has_value() || !graph.has_value() || !ui.has_value())
    {
        return false;
    }
    const auto ticks = [](FILETIME a_time)
    { return (static_cast<std::uint64_t>(a_time.dwHighDateTime) << 32) | a_time.dwLowDateTime; };
    a_sample.cpuTicks = ticks(kernel) + ticks(user);
    a_sample.frames = progress.try_value()->renderedFrames;
    a_sample.frame = frame.take_value();
    a_sample.graph = graph.take_value();
    a_sample.ui = ui.take_value();
    return true;
}

/// @brief 測定中は通常の Pump と終端の確認だけを行う
bool advance(cue::EditorHost &a_host, Clock::time_point a_until)
{
    const auto deadline = a_until + 30s;
    do
    {
        if (Clock::now() >= deadline)
        {
            std::fprintf(stderr, "performance settings timeout\n");
            return false;
        }
        auto step = a_host.step();
        if (!step.has_value() || !*step.try_value())
        {
            std::fprintf(stderr, "step failed: %s\n", step.has_value() ? "closed" : step.try_error()->operation.c_str());
            return false;
        }
    } while (Clock::now() < a_until || a_host.has_pending_performance_settings());
    return true;
}

/// @brief 各系列は別の境界で採取するため、分母も個別に記録する
struct Series final
{
    const char *name;
    const cue::TimingStatistics &value;
};

/// @brief 待機の確認と実待機、Present 本体と統計取得を個別に出力する
auto series(const Snapshot &a_sample)
{
    const auto &f = a_sample.frame;
    const auto &g = a_sample.graph;
    return std::array{
        Series{"interval", f.frameInterval}, Series{"limit", f.limitWait},
        Series{"permit", f.permitWait}, Series{"permitBlocked", f.permitBlocked},
        Series{"admission", g.admissionWait}, Series{"mainGpu", g.mainGpuWait},
        Series{"mainGpuBlocked", g.mainGpuBlocked}, Series{"mainDxgi", g.mainPresentationWait},
        Series{"mainDxgiBlocked", g.mainPresentationBlocked}, Series{"mainResource", g.mainResourceWait},
        Series{"mainResourceBlocked", g.mainResourceBlocked}, Series{"renderGpu", g.gpuQueueWait},
        Series{"renderGpuBlocked", g.gpuQueueBlocked}, Series{"renderDxgi", g.presentationReadyWait},
        Series{"renderDxgiBlocked", g.presentationReadyBlocked}, Series{"reuse", g.frameWait},
        Series{"reuseBlocked", g.frameBlocked}, Series{"ring", a_sample.ui.ringWait},
        Series{"ringBlocked", a_sample.ui.ringBlocked}, Series{"present", g.presentApi},
        Series{"statistics", g.presentationStatistics}, Series{"ui", a_sample.ui.uiBuild},
        Series{"render", f.render}};
}

/// @brief 設定変更の完了後に同じ長さの Warmup と本計測を行う
bool measure(cue::EditorHost &a_host, unsigned a_buffers, unsigned a_queue, bool a_sync, unsigned a_cap)
{
    cue::PerformanceSettings settings;
    settings.gpu = {a_buffers, a_buffers};
    settings.frame = cue::frame_config_for_buffering(settings.frame, a_buffers);
    settings.frame.maxFps = a_cap;
    auto &present = settings.presentation;
    present.bufferCount = 2;
    present.isWaitableEnabled = a_queue != 0;
    present.maxQueuedFrames = a_queue ? a_queue : 1;
    present.isVSyncEnabled = a_sync;
    present.isTearingAllowed = !a_sync;
    if (!a_host.request_performance_settings(settings).has_value() || !advance(a_host, Clock::now()) ||
        !advance(a_host, Clock::now() + 2s))
    {
        return false;
    }
    auto status = a_host.performance_settings_status();
    if (!status.has_value())
    {
        return false;
    }
    const auto &applied = status.try_value()->effective;
    const auto &swap = applied.presentation;
    if (applied.gpu != settings.gpu || applied.frame.maxFps != a_cap ||
        applied.frame.useWorkerThreads != (a_buffers > 1) || swap.bufferCount != 2 || swap.isVSyncEnabled != a_sync ||
        swap.isTearingAllowed != !a_sync || swap.isWaitableEnabled != present.isWaitableEnabled ||
        swap.maxQueuedFrames != (a_queue ? std::optional(a_queue) : std::nullopt))
    {
        std::fprintf(stderr, "settings fallback\n");
        return false;
    }

    // Editor の Graph 統計は直近の UI 構築時点であり、現在の Worker 完了数とは境界が異なる
    Snapshot start, end;
    if (!capture(a_host, start) || !advance(a_host, start.time + 6s) || !capture(a_host, end) ||
        end.frames <= start.frames || end.graph.presentApi.totalSampleCount <= start.graph.presentApi.totalSampleCount)
    {
        return false;
    }
    const auto duration = std::chrono::duration<double>(end.time - start.time).count();
    const auto frames = end.frames - start.frames;
    const auto before = series(start);
    const auto after = series(end);
    // 期間中に Reset や合計値の Overflow があれば、その条件を無効とする
    for (std::size_t i = 0; i < after.size(); ++i)
    {
        const auto &a = before[i].value;
        const auto &b = after[i].value;
        if (!a.totalDuration || !b.totalDuration || b.totalSampleCount < a.totalSampleCount ||
            *b.totalDuration < *a.totalDuration)
        {
            return false;
        }
    }
    std::printf("%u,%u,%d,%u,%u,%.6f,%llu,%.3f,%.3f", a_buffers, a_queue, a_sync, a_cap,
                end.graph.presentation.nominalRefreshHz, duration, static_cast<unsigned long long>(frames),
                frames / duration, (end.cpuTicks - start.cpuTicks) * 0.0001);
    for (std::size_t i = 0; i < after.size(); ++i)
    {
        const auto &a = before[i].value;
        const auto &b = after[i].value;
        std::printf(",%llu,%lld", static_cast<unsigned long long>(b.totalSampleCount - a.totalSampleCount),
                    static_cast<long long>((*b.totalDuration - *a.totalDuration).count()));
    }
    std::puts("");
    std::fflush(stdout);
    return true;
}
} // namespace

/// @brief 同じ診断 UI を連続表示し、構成ごとの結果を CSV で標準出力へ返す
int main(int a_count, char **a_arguments)
{
    const bool throughputOnly = a_count == 2 && std::string_view(a_arguments[1]) == "--throughput";
    if (a_count != 1 && !throughputOnly)
    {
        return 4;
    }
    cue::EditorHostConfig config;
    config.window.title = "CueEngine GPU Wait Probe";
    config.window.clientSize = {1280, 720};
    config.imgui.settingsFile.clear();
    cue::EditorHost host(std::move(config));
    auto initialized = host.initialize();
    if (!initialized.has_value())
    {
        std::fprintf(stderr, "initialize failed: %s\n", initialized.try_error()->operation.c_str());
        return 1;
    }
    std::printf("buffering,queue,vsync,cap,hz,seconds,frames,fps,cpuMs");
    const Snapshot empty;
    for (const auto &item : series(empty))
    {
        std::printf(",%sCount,%sNs", item.name, item.name);
    }
    std::puts("");
    for (const unsigned cap : {0u, 60u})
    {
        for (const bool sync : {false, true})
        {
            if (throughputOnly && (sync || cap != 0))
            {
                continue;
            }
            for (const unsigned buffers : {1u, 2u, 3u})
            {
                for (const unsigned queue : {0u, 1u, 2u})
                {
                    if (!measure(host, buffers, queue, sync, cap))
                    {
                        std::fprintf(stderr, "invalid interval: %u,%u,%d,%u\n", buffers, queue, sync, cap);
                        return 2;
                    }
                }
            }
        }
    }
    return host.shutdown().has_value() ? 0 : 3;
}

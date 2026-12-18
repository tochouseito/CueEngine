#include <Profiler/TracyProfiling.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

#include <tracy/TracyC.h>
#include <tracyx/LiveFrameBridge.hpp>
#include <windows.h>

#include <Profiler/TimingTrace.h>

namespace cue
{
namespace
{
/// @brief Agent が利用できない場合も、Tracy の CPU 計測とゲームの実行を継続する
[[nodiscard]] tracyx::LiveFrameBridge *frame_bridge() noexcept
{
    static const auto bridge = []() noexcept
    {
        std::unique_ptr<tracyx::LiveFrameBridge> result;
        try
        {
            result = std::make_unique<tracyx::LiveFrameBridge>();
        }
        catch (...)
        {
            // 任意機能の初期化に失敗した場合は FrameMark だけを送る
        }
        return result;
    }();
    return bridge.get();
}
} // namespace

namespace tracy_profiling_detail
{
Zone begin_zone(const char *a_name, std::uint64_t a_frame, std::source_location a_location) noexcept
{
    if (!TracyCIsConnected)
        return {};

    // 既存の計測点をそのまま使い、登録先に計測点の名前と呼出位置を所有させる
    const char *source = a_location.file_name();
    const char *function = a_location.function_name();
    const auto location = ___tracy_alloc_srcloc_name(
        a_location.line(), source, std::strlen(source), function, std::strlen(function),
        a_name, std::strlen(a_name), 0);
    const auto context = ___tracy_emit_zone_begin_alloc(location, 1);
    // 切断が競合すると Active 以外は未定義になる
    if (!context.active)
        return {};
    if (a_frame != k_unknownTimingFrame)
        TracyCZoneValue(context, a_frame + 1);
    return {context.id, context.active, context.connectionId};
}

void end_zone(Zone &a_zone) noexcept
{
    if (a_zone.active)
    {
        const TracyCZoneCtx context{a_zone.id, a_zone.active, a_zone.connectionId};
        TracyCZoneEnd(context);
        a_zone.active = 0;
    }
}
} // namespace tracy_profiling_detail

bool tracy_is_connected() noexcept
{
    return TracyCIsConnected;
}

void mark_tracy_frame(std::uint64_t a_frame) noexcept
{
    if (a_frame == k_unknownTimingFrame || !TracyCIsConnected)
        return;

    // ETW と同じ QPC で Tracy の FrameMark を挟み、別プロセスで時刻を対応させる
    LARGE_INTEGER before{}, after{};
    const bool hasBefore = QueryPerformanceCounter(&before) != FALSE;
    TracyCFrameMark;
    if (hasBefore && QueryPerformanceCounter(&after) && before.QuadPart > 0 && after.QuadPart >= before.QuadPart)
    {
        // TracyX の Session と同じ 1 始まりに揃える
        if (auto *bridge = frame_bridge())
            (void)bridge->Push({a_frame + 1, static_cast<std::uint64_t>(before.QuadPart),
                                static_cast<std::uint64_t>(after.QuadPart), 0});
    }
}

void trace_tracy_gpu_pass(std::string_view a_pass, std::uint64_t a_frame, std::chrono::nanoseconds a_duration) noexcept
{
    if (!TracyCIsConnected || a_pass.empty())
        return;

    // 読戻しが完了した時点の Message に提出時の Frame ID を残し、GPU の開始時刻と混同しない
    char message[256]{};
    const auto nameLength = static_cast<int>((std::min)(a_pass.size(), std::size_t{128}));
    const auto milliseconds = std::chrono::duration<double, std::milli>(a_duration).count();
    const auto length = a_frame == k_unknownTimingFrame
        ? std::snprintf(message, sizeof(message), "GPU %.*s %.3f ms", nameLength, a_pass.data(), milliseconds)
        : std::snprintf(message, sizeof(message), "GPU %.*s frame %llu %.3f ms", nameLength, a_pass.data(),
                        static_cast<unsigned long long>(a_frame + 1), milliseconds);
    if (length > 0)
        TracyCMessageC(message, (std::min)(static_cast<std::size_t>(length), sizeof(message) - 1), 0x5BA7F2);
}

void trace_tracy_draw_candidates(const char *a_view, std::uint64_t a_frame, const char *a_culling,
                                std::uint32_t a_candidatesBeforeCulling,
                                std::uint32_t a_candidatesAfterCulling) noexcept
{
    if (!TracyCIsConnected)
    {
        return;
    }

    // GPU Pass の Message と同じ 1 始まりの Frame ID で、切替前後の候補数を照合する
    char message[160]{};
    const auto length = std::snprintf(message, sizeof(message), "DrawCandidates %s frame %llu mode %s %u -> %u",
                                      a_view, static_cast<unsigned long long>(a_frame + 1),
                                      a_culling,
                                      a_candidatesBeforeCulling, a_candidatesAfterCulling);
    if (length > 0)
    {
        TracyCMessageC(message, (std::min)(static_cast<std::size_t>(length), sizeof(message) - 1), 0x71C7A6);
    }
}

void trace_tracy_scene_triangles(const char *a_view, std::uint64_t a_frame, std::uint64_t a_triangles) noexcept
{
    if (!TracyCIsConnected)
    {
        return;
    }
    char message[100]{};
    const auto length = std::snprintf(message, sizeof(message), "SceneTriangles %s frame %llu %llu",
        a_view, static_cast<unsigned long long>(a_frame + 1), static_cast<unsigned long long>(a_triangles));
    if (length > 0)
    {
        TracyCMessageC(message, (std::min)(static_cast<std::size_t>(length), sizeof(message) - 1), 0x71C7A6);
    }
}

void trace_tracy_scene_work(std::uint64_t a_frame, const char *a_culling, const char *a_indirectBuild,
                           std::chrono::nanoseconds a_prepareTime, std::chrono::nanoseconds a_indirectTime,
                           std::uint64_t a_uploadBytes) noexcept
{
    if (!TracyCIsConnected)
    {
        return;
    }

    const auto prepareUs = std::chrono::duration_cast<std::chrono::microseconds>(a_prepareTime).count();
    const auto indirectUs = std::chrono::duration_cast<std::chrono::microseconds>(a_indirectTime).count();
    char message[220]{};
    const auto length = std::snprintf(message, sizeof(message),
        "SceneWork frame %llu mode %s indirect %s prepare_us %lld indirect_us %lld upload_bytes %llu",
        static_cast<unsigned long long>(a_frame + 1), a_culling, a_indirectBuild, static_cast<long long>(prepareUs),
        static_cast<long long>(indirectUs), static_cast<unsigned long long>(a_uploadBytes));
    if (length > 0)
    {
        TracyCMessageC(message, (std::min)(static_cast<std::size_t>(length), sizeof(message) - 1), 0x71C7A6);
    }
}
} // namespace cue

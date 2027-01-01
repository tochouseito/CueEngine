#include <Profiler/TracyProfiling.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>

#include <tracy/Tracy.hpp>
#include <tracy/TracyC.h>
#include <tracyx/LiveFrameBridge.hpp>
#include <windows.h>
#include <psapi.h>

#include <Foundation/CpuMemory.h>
#include <Memory/MemoryActivity.h>
#include <Profiler/TimingTrace.h>
#include <Profiler/TransferTrace.h>

namespace cue
{
namespace
{
// 画像は各 Render Thread で FrameMark を発行した区間にだけ割り当てる
thread_local std::uint64_t s_imageFrame = k_unknownTimingFrame;
thread_local std::uint64_t s_imageSerial = 0;
thread_local std::uint64_t s_imageConnection = 0;
std::atomic<std::uint64_t> s_uploadBytes{0};
std::atomic<std::uint64_t> s_copyBytes{0};

struct FrameActivity final
{
    std::uint64_t connection = 0;
    std::uint64_t lastFrame = k_unknownTimingFrame;
    std::uint64_t upload = 0;
    std::uint64_t copy = 0;
    MemoryActivity memory;
    std::uint64_t sampleFrame = 0;
    std::uint64_t resident = 0;
    std::chrono::steady_clock::time_point nextQuery{};
};
thread_local FrameActivity s_activity;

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

void trace_tracy_pool_work(std::uint64_t a_tick, const TracyObjectPoolWork &a_work) noexcept
{
    if (!TracyCIsConnected)
    {
        return;
    }
    // Host の集計を使い、ゲーム DLL 側にある別の Allocator の値を混ぜない
    const auto world = cpu_memory_statistics(CpuMemoryUse::World);
    const auto asset = cpu_memory_statistics(CpuMemoryUse::Asset);
    const auto script = cpu_memory_statistics(CpuMemoryUse::Script);
    char message[512]{};
    const auto length = std::snprintf(message, sizeof(message),
        "CuePool1 tick %llu pools %llu instances %llu used %llu available %llu pending %llu expansions %llu "
        "exhaustions %llu world %zu asset %zu script %zu allocations %zu releases %zu",
        a_tick, a_work.pools, a_work.instances, a_work.inUse, a_work.available, a_work.pending, a_work.expansions,
        a_work.exhaustions, world.allocatedBytes, asset.allocatedBytes, script.allocatedBytes,
        world.allocationCount + asset.allocationCount + script.allocationCount,
        world.releaseCount + asset.releaseCount + script.releaseCount);
    if (length > 0 && static_cast<std::size_t>(length) < sizeof(message))
    {
        TracyCMessageC(message, static_cast<std::size_t>(length), 0x71C7A6);
    }
}

/// @brief On-demand Client で接続ごとに更新される世代を取得する
std::uint64_t tracy_connection_id() noexcept
{
    return tracy::GetProfiler().ConnectionId();
}

/// @brief 通常の Message として記録し、保存済み Capture とライブの双方へ同じデータを渡す
void trace_tracy_graph(std::string_view a_record) noexcept
{
    if (TracyCIsConnected && !a_record.empty() && a_record.size() < 65535)
    {
        TracyCMessageC(a_record.data(), a_record.size(), 0xB194EA);
    }
}

/// @brief 通常 Build はヘッダーで除外し、開発計測時もロックや Message 生成は行わない
void trace_upload_write(std::uint64_t a_bytes) noexcept
{
    s_uploadBytes.fetch_add(a_bytes, std::memory_order_relaxed);
}

std::uint64_t traced_upload_bytes() noexcept
{
    return s_uploadBytes.load(std::memory_order_relaxed);
}

/// @brief GPU 用コマンドに記録した実データの長さを加算する
void trace_copy_recorded(std::uint64_t a_bytes) noexcept
{
    s_copyBytes.fetch_add(a_bytes, std::memory_order_relaxed);
}

/// @brief 用途別に保持中と使用中を区別する。確保・返却・再利用はプロセス起動後の累計を渡す
void trace_cpu_memory(std::uint64_t a_frame) noexcept
{
    for (std::uint8_t index = 0; index < static_cast<std::uint8_t>(CpuMemoryUse::Count); ++index)
    {
        const auto use = static_cast<CpuMemoryUse>(index);
        const auto name = cpu_memory_name(use);
        const auto statistics = cpu_memory_statistics(use);
        char record[320]{};
        const auto length = std::snprintf(
            record, sizeof(record), "CueCpuMem1 %llu %.*s %zu %zu %zu %zu %zu %zu %zu %zu %zu",
            a_frame, static_cast<int>(name.size()), name.data(), statistics.allocatedBytes, statistics.retainedBytes,
            statistics.peakAllocatedBytes, statistics.allocationCount, statistics.releaseCount, statistics.reuseCount,
            statistics.rejectionCount, statistics.pendingBytes, statistics.byteLimit);
        if (length > 0 && static_cast<std::size_t>(length) < sizeof(record))
        {
            trace_tracy_graph({record, static_cast<std::size_t>(length)});
        }
    }
}

/// @brief 初回は接続前の処理を含めない。以後は前回提出からの差分を採取する
void trace_frame_activity(std::uint64_t a_frame) noexcept
{
    if (a_frame == k_unknownTimingFrame || !tracy_is_connected())
    {
        return;
    }
    auto &last = s_activity;
    const auto connection = tracy_connection_id();
    if (last.connection == connection && last.lastFrame == a_frame)
    {
        return;
    }
    const auto upload = s_uploadBytes.load(std::memory_order_relaxed);
    const auto copy = s_copyBytes.load(std::memory_order_relaxed);
    const auto memory = memory_activity();
    const auto frame = a_frame + 1;
    if (last.connection != connection || last.lastFrame == k_unknownTimingFrame)
    {
        last = {connection, a_frame, upload, copy, memory};
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= last.nextQuery)
    {
        last.nextQuery = now + std::chrono::milliseconds(500);
        trace_cpu_memory(frame);
        PROCESS_MEMORY_COUNTERS process{};
        last.sampleFrame = GetProcessMemoryInfo(GetCurrentProcess(), &process, sizeof(process)) ? frame : 0;
        last.resident = process.WorkingSetSize;
    }
    char record[256]{};
    const auto held = memory.allocated >= memory.released ? memory.allocated - memory.released : 0;
    const auto length = std::snprintf(record, sizeof(record), "CueMem1 %llu %llu %llu %llu %llu %llu %llu %llu",
        frame, held, memory.allocated - last.memory.allocated, memory.released - last.memory.released,
        upload - last.upload, copy - last.copy, last.sampleFrame, last.resident);
    if (length > 0 && static_cast<std::size_t>(length) < sizeof(record))
    {
        trace_tracy_graph({record, static_cast<std::size_t>(length)});
    }
    last.memory = memory;
    last.lastFrame = a_frame;
    last.upload = upload;
    last.copy = copy;
}

/// @brief 撮影は既定無効。特定 Frame の指定があれば間隔指定よりも優先し、対象外は転送しない
std::uint64_t reserve_tracy_image(std::uint64_t a_frame) noexcept
{
    struct ImageRequest final
    {
        std::uint64_t frame = 0;
        std::uint64_t interval = 0;
    };
    static const auto request = []() noexcept -> ImageRequest
    {
        char value[32]{};
        auto length = GetEnvironmentVariableA("CUE_TRACY_IMAGE_FRAME", value, sizeof(value));
        const bool single = length != 0;
        if (!single)
        {
            length = GetEnvironmentVariableA("CUE_TRACY_IMAGE_INTERVAL", value, sizeof(value));
        }
        if (length == 0 || length >= sizeof(value))
        {
            return {};
        }
        std::uint64_t frames = 0;
        const auto parsed = std::from_chars(value, value + length, frames);
        if (parsed.ec != std::errc{} || parsed.ptr != value + length)
        {
            return {};
        }
        return single ? ImageRequest{frames, 0} : ImageRequest{0, frames >= 2 ? frames : 0};
    }();
    if (a_frame == k_unknownTimingFrame || a_frame != s_imageFrame ||
        (request.frame != a_frame + 1 && (!request.interval || a_frame % request.interval != 0)) ||
        !tracy_is_connected() || s_imageConnection != tracy_connection_id())
    {
        return 0;
    }
    s_imageFrame = k_unknownTimingFrame;
    return s_imageSerial;
}

/// @brief FrameMark が Render の先頭にあるので、次の Mark 発行後が Tracy の画像 Offset 0
void trace_tracy_image(std::uint64_t a_serial, std::uint64_t a_connection, std::span<const std::uint32_t> a_rgba,
                       std::uint16_t a_width, std::uint16_t a_height) noexcept
{
    if (a_serial == 0 || a_serial >= s_imageSerial || s_imageSerial - a_serial > 256 ||
        a_connection != s_imageConnection || a_connection != tracy_connection_id() || !tracy_is_connected() ||
        !a_width || !a_height || a_width % 4 || a_height % 4 ||
        a_rgba.size() != static_cast<std::size_t>(a_width) * a_height || a_rgba.size() > 320u * 180u)
    {
        return;
    }
    TracyCFrameImage(a_rgba.data(), a_width, a_height, static_cast<std::uint8_t>(s_imageSerial - a_serial - 1), 0);
}

void mark_tracy_frame(std::uint64_t a_frame) noexcept
{
    if (a_frame == k_unknownTimingFrame || !TracyCIsConnected)
        return;

    // ETW と同じ QPC で Tracy の FrameMark を挟み、別プロセスで時刻を対応させる
    LARGE_INTEGER before{}, after{};
    const bool hasBefore = QueryPerformanceCounter(&before) != FALSE;
    TracyCFrameMark;
    s_imageFrame = a_frame;
    s_imageConnection = tracy_connection_id();
    ++s_imageSerial;
    if (s_activity.connection != s_imageConnection || s_activity.lastFrame == k_unknownTimingFrame)
    {
        s_activity = {s_imageConnection, a_frame == 0 ? k_unknownTimingFrame - 1 : a_frame - 1,
                      s_uploadBytes.load(std::memory_order_relaxed), s_copyBytes.load(std::memory_order_relaxed),
                      memory_activity()};
    }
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

void trace_tracy_effect_work(std::uint64_t a_frame, bool a_preview, const TracyEffectWork &a_work) noexcept
{
    if (!TracyCIsConnected || a_frame == k_unknownTimingFrame)
    {
        return;
    }
    const auto slots = a_work.sprites + a_work.meshes + a_work.trails + a_work.ribbons + a_work.beams + a_work.rings;
    char message[300]{};
    const auto length = std::snprintf(message, sizeof(message),
        "EffectWork %s frame %llu emitters %u skipped %llu slots %u sprite %u mesh %u trail %u ribbon %u "
        "beam %u ring %u preview_points %u preview_spots %u",
        a_preview ? "EffectPreview" : "Scene.Particles", static_cast<unsigned long long>(a_frame + 1),
        a_work.emitters, static_cast<unsigned long long>(a_work.skippedEmitters), slots, a_work.sprites,
        a_work.meshes, a_work.trails,
        a_work.ribbons, a_work.beams, a_work.rings, a_work.previewPoints, a_work.previewSpots);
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

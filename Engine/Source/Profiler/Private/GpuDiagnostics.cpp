#include <Profiler/GpuDiagnostics.h>

#include <algorithm>
#include <cstdio>
#include <mutex>

#include <Platform/Diagnostics.h>
#include <Profiler/TracyProfiling.h>

namespace cue
{
namespace
{
std::mutex s_mutex;
std::array<GpuDiagnostic, 128> s_history{};
std::size_t s_next = 0;
std::size_t s_count = 0;
} // namespace

/// @brief Logger 内から履歴を参照しても再入しないよう、配列の更新中だけ排他する
void report_gpu_diagnostic(const GpuDiagnostic &a_record, bool a_sendToTracy) noexcept
{
    {
        std::lock_guard guard(s_mutex);
        s_history[s_next] = a_record;
        s_next = (s_next + 1) % s_history.size();
        s_count = (std::min)(s_history.size(), s_count + 1);
    }
    char message[384]{};
    const auto *kind = a_record.dropped ? "Overflow" : (a_record.isAssertion ? "Assert" : "Printf");
    std::snprintf(message, sizeof(message),
                  "Frame %llu %.95s [%u] %s #%u thread (%u,%u,%u) values (%u,%u,%u) dropped %u", a_record.frame,
                  a_record.passName.data(), a_record.pass, kind, a_record.code, a_record.thread[0], a_record.thread[1],
                  a_record.thread[2], a_record.values[0], a_record.values[1], a_record.values[2], a_record.dropped);
    report_log("GPU", message,
               a_record.dropped ? LogLevel::Warning : (a_record.isAssertion ? LogLevel::Error : LogLevel::Info));
#if defined(CUE_ENABLE_TRACYX)
    if (a_sendToTracy && a_record.frame != 0)
    {
        // 文字列のパス名は Graph 側の定義から引く。欠落を通常の Printf と区別する
        const auto length = std::snprintf(message, sizeof(message), "CueFG1 %llu G %llu %u %s %u %u %u %u %u %u %u %u",
                                          a_record.plan, a_record.frame, a_record.pass, kind, a_record.code,
                                          a_record.thread[0], a_record.thread[1], a_record.thread[2],
                                          a_record.values[0], a_record.values[1], a_record.values[2], a_record.dropped);
        if (length > 0 && static_cast<std::size_t>(length) < sizeof(message))
        {
            trace_tracy_graph({message, static_cast<std::size_t>(length)});
        }
    }
#else
    (void)a_sendToTracy;
#endif
}

/// @brief 最古の通知から順に複写し、呼出側での表示中は記録を止めない
std::vector<GpuDiagnostic> gpu_diagnostics()
{
    std::lock_guard guard(s_mutex);
    std::vector<GpuDiagnostic> result;
    result.reserve(s_count);
    for (std::size_t i = 0; i < s_count; ++i)
    {
        result.push_back(s_history[(s_next + s_history.size() - s_count + i) % s_history.size()]);
    }
    return result;
}
} // namespace cue

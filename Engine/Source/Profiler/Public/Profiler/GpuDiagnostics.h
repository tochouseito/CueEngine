#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace cue
{
/// @brief GPU の診断を所有値で保存する。Frame は TracyX と同じ 1 始まり、0 は未計測
struct GpuDiagnostic final
{
    std::uint64_t frame = 0;
    std::uint64_t plan = 0;
    std::uint32_t pass = 0;
    std::uint32_t code = 0;
    std::array<std::uint32_t, 3> thread{};
    std::array<std::uint32_t, 3> values{};
    std::array<char, 96> passName{};
    std::uint32_t dropped = 0;
    bool isAssertion = false;
};

/// @brief 非同期回収済みの値を固定長の履歴、Editor の Logger と接続済み Viewer に通知する
void report_gpu_diagnostic(const GpuDiagnostic &a_record, bool a_sendToTracy) noexcept;

/// @brief 任意 Thread から直近の 128 件を時系列順に取得する
[[nodiscard]] std::vector<GpuDiagnostic> gpu_diagnostics();
} // namespace cue

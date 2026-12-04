#pragma once

#include <chrono>
#include <cstdint>
#include <source_location>
#include <string_view>

namespace cue
{
namespace tracy_profiling_detail
{
#if defined(CUE_ENABLE_TRACYX)
/// @brief 外部 Header の型を公開せず、開始した Zone を同じ Thread で閉じる
struct Zone final
{
    std::uint32_t id = 0;
    std::int32_t active = 0;
    std::uint64_t connectionId = 0;
};

/// @brief 区間の呼出位置と論理 Frame を Tracy Client へ渡す
[[nodiscard]] Zone begin_zone(const char *a_name, std::uint64_t a_frame, std::source_location a_location) noexcept;

/// @brief 切断済みの接続には終了 Event を送らず、開始した Zone だけを閉じる
void end_zone(Zone &a_zone) noexcept;
#endif
} // namespace tracy_profiling_detail

#if defined(CUE_ENABLE_TRACYX)
/// @brief 終了時の GPU 計測など、接続中だけ必要な処理を判定する
[[nodiscard]] bool tracy_is_connected() noexcept;

/// @brief Render の開始を FrameMark として通知し、Agent へ同じ境界の時刻を渡す
/// 同じ FrameController の Render Thread から、論理 Frame ごとに一度だけ呼ぶ
void mark_tracy_frame(std::uint64_t a_frame) noexcept;

/// @brief 完了済み GPU Pass の時間と提出時の Frame を渡す。追加 Query や GPU 待機は行わない
void trace_tracy_gpu_pass(std::string_view a_pass, std::uint64_t a_frame,
                         std::chrono::nanoseconds a_duration) noexcept;
#else
/// @brief TracyX を含まない Build に接続は存在しない
[[nodiscard]] constexpr bool tracy_is_connected() noexcept { return false; }

/// @brief 計測なしの Build で FrameController の呼出を残さない
inline void mark_tracy_frame(std::uint64_t) noexcept {}

/// @brief 計測なしの Build で GPU 時間の出力を残さない
inline void trace_tracy_gpu_pass(std::string_view, std::uint64_t, std::chrono::nanoseconds) noexcept {}
#endif
} // namespace cue

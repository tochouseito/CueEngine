#pragma once

#include <cstdint>

namespace cue
{
#if defined(CUE_ENABLE_TRACYX)
/// @brief CPU から Upload Heap への書込み成功量。並列 Worker の書込みを含む
void trace_upload_write(std::uint64_t a_bytes) noexcept;
/// @brief 計測開始からの Upload 書込み成功量を返す。並列実行時は全スレッドを含む
[[nodiscard]] std::uint64_t traced_upload_bytes() noexcept;
/// @brief バッファ・テクスチャへの Copy 記録量。実際にバスを通った通信量とは異なる
void trace_copy_recorded(std::uint64_t a_bytes) noexcept;
/// @brief 提出境界ごとに CPU メモリと転送量を同じ Frame ID で送る
void trace_frame_activity(std::uint64_t a_frame) noexcept;
#else
inline void trace_upload_write(std::uint64_t) noexcept {}
inline void trace_copy_recorded(std::uint64_t) noexcept {}
inline void trace_frame_activity(std::uint64_t) noexcept {}
#endif
} // namespace cue

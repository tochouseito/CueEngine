#pragma once

#include <cstdint>

namespace cue
{
/// @brief 全 MemoryAllocator の成功した確保と返却の累積量。計測無効の構成では 0 を返す
struct MemoryActivity final
{
    std::uint64_t allocated = 0;
    std::uint64_t released = 0;
};

/// @brief 異なる Thread の累計をサンプリングする。厳密な個別使用量は各 Allocator の statistics を使う
[[nodiscard]] MemoryActivity memory_activity() noexcept;
} // namespace cue

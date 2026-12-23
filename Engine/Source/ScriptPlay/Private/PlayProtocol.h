#pragma once

#include <cstdint>

namespace cue::play_protocol
{
// Editor と PlayHost の通信形式を変更した際は、異常応答の試験でも同じ版の Header を使う
inline constexpr std::uint32_t k_magic = 0x4355504c;
inline constexpr std::uint32_t k_version = 28;
} // namespace cue::play_protocol

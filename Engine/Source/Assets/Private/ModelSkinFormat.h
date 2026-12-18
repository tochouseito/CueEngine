#pragma once

#include <cstddef>
#include <cstdint>

namespace cue::detail
{
// Ozz Runtime と Format の読込時に、骨格と Clip の確保量を制限する
inline constexpr std::uint32_t k_maxSkinJoints = 1024;
inline constexpr std::uint32_t k_maxSkinClips = 256;
inline constexpr std::size_t k_maxSkinNameBytes = 1024;
} // namespace cue::detail

#pragma once

#include <cstddef>
#include <span>

#include <Assets/TextureData.h>

namespace cue
{
/// @brief 2:1 の RGBA8 正距円筒画像を、6 面と Mip を持つ Cubemap へ変換する
/// 入力は呼出中だけ借用し、光量の補間は線形色で行う
[[nodiscard]] Result<TextureData> make_panorama_cubemap(const TextureData &a_panorama);

/// @brief Radiance RGBE の正距円筒画像を、HDR を保持した Cubemap へ変換する
/// 入力は呼出中だけ借用し、出力は線形 RGBA16Float の所有データ
[[nodiscard]] Result<TextureData> make_panorama_cubemap(std::span<const std::byte> a_radianceBytes);
} // namespace cue

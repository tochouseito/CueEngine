#pragma once

#include <cstddef>

namespace cue
{
// Scene／Prefab の制作本文は Object 数で制限せず、保存・読み込み・Play・Cook で同じ Byte 上限を使う
inline constexpr std::size_t k_maxSceneAssetBytes = 8 * 1024 * 1024;

// 製品 Scene に Cook が前置する SH 係数 27 個と鏡面 IBL フラグの領域。制作本文や Prefab には流用しない
inline constexpr std::size_t k_maxSceneCookHeaderBytes = 1024;
inline constexpr std::size_t k_maxPackedSceneBytes = k_maxSceneAssetBytes + k_maxSceneCookHeaderBytes;
} // namespace cue

#pragma once

#include <cstddef>

namespace cue
{
// 制作時の Scene／Prefab、Cook、AssetPack が共有する単体本文の読み込み上限
inline constexpr std::size_t k_maxSceneAssetBytes = 8 * 1024 * 1024;
} // namespace cue

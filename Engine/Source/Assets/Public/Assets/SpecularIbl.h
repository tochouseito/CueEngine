#pragma once

#include <Assets/TextureData.h>

namespace cue
{
/// @brief HDR Cube の Mip 0 を保持し、以降を粗さ 0〜1 に対応する GGX の環境光へ置き換える
/// 入力は呼出中だけ借用する。結果が成功した時だけ、全 Face・Mip の所有値を返す
[[nodiscard]] Result<TextureData> prefilter_specular_ibl(const TextureData &a_texture);

/// @brief Editor と Play 用に元の Asset ID を保ったまま、粗さ別 Mip を所有する別世代を作る
[[nodiscard]] Result<std::shared_ptr<const TextureResource>> make_specular_ibl_preview(const TextureResource &a_source);
} // namespace cue

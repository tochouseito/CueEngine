#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include <Foundation/Result.h>
#include <RenderData/AnimationController.h>

namespace cue
{
// パラメーター・遷移・2D 点の上限まで格納でき、単体ファイルも読込前に制限できる
inline constexpr std::size_t k_maxAnimationControllerBytes = 1024 * 1024;

/// @brief .cueanimcontroller または Scene 内の単一行を検証し、実行状態を含まない所有値を返す
/// 入力は呼出中だけ借用する。並行呼出可能で、失敗時に部分的な定義を返さない
[[nodiscard]] Result<AnimationController> parse_animation_controller(std::string_view a_text);

/// @brief 検証済みの定義を単体ファイルと Scene／Prefab の両方に使用できる改行なしの UTF-8 に変換する
/// 入力は呼出中だけ借用する。並行読取可能で、ファイルの置換は呼出側で行う
[[nodiscard]] Result<std::string> serialize_animation_controller(const AnimationController &a_controller);
} // namespace cue

#pragma once

#include <cstdint>

namespace cue
{
/// @brief 粒子の描画形状。Asset、Play IPC と Shader で値を共有する
enum class EffectRenderMode : std::uint32_t
{
    Sprite = 0,
    Mesh = 1,
    Trail = 2,
    Ribbon = 3,
    Beam = 4,
    Ring = 5,
};

/// @brief 未知の Emitter 形状が GPU に渡らないように検証する
[[nodiscard]] constexpr bool is_valid_effect_render_mode(EffectRenderMode a_mode) noexcept
{
    return a_mode == EffectRenderMode::Sprite || a_mode == EffectRenderMode::Mesh ||
           a_mode == EffectRenderMode::Trail || a_mode == EffectRenderMode::Ribbon ||
           a_mode == EffectRenderMode::Beam || a_mode == EffectRenderMode::Ring;
}
} // namespace cue

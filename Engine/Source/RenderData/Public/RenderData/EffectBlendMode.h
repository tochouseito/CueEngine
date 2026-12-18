#pragma once

#include <cstdint>

namespace cue
{
/// @brief Emitter の合成方式。値は Play IPC と粒子 Shader の受け渡しに使う
enum class EffectBlendMode : std::uint32_t
{
    Additive = 0,
    Alpha = 1,
};

/// @brief Asset と Play IPC で未知の合成方式を拒否する
[[nodiscard]] constexpr bool is_valid_effect_blend_mode(EffectBlendMode a_mode) noexcept
{
    return a_mode == EffectBlendMode::Additive || a_mode == EffectBlendMode::Alpha;
}
} // namespace cue

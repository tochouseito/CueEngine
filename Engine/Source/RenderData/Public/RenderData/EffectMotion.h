#pragma once

namespace cue
{
/// @brief Emitter の GPU 軌道を調整する。初期値 0 では従来の軌道を使う
struct EffectMotion final
{
    float drag = 0.0f;
    float noise = 0.0f;
    float attractor = 0.0f;

    /// @brief 旧 Asset で表現できるか保存時に判定する
    bool operator==(const EffectMotion &) const = default;
};

inline constexpr float k_maxEffectDrag = 10.0f;
inline constexpr float k_maxEffectNoise = 10.0f;
inline constexpr float k_maxEffectAttractor = 10.0f;

/// @brief 保存・Play IPC・Renderer で同じ軌道係数の範囲を扱う
[[nodiscard]] constexpr bool is_valid_effect_motion(const EffectMotion &a_motion) noexcept
{
    return a_motion.drag >= 0.0f && a_motion.drag <= k_maxEffectDrag &&
           a_motion.noise >= 0.0f && a_motion.noise <= k_maxEffectNoise &&
           a_motion.attractor >= 0.0f && a_motion.attractor <= k_maxEffectAttractor;
}
} // namespace cue

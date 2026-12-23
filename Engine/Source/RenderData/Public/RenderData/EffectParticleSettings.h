#pragma once

#include <array>
#include <cstdint>

namespace cue
{
/// @brief 更新時刻と Seed から復元する軌道と描画形状の係数。初期値で旧 Emitter の軌道を維持する
struct EffectParticleSettings final
{
    float gravity = -4.0f;
    float spread = 0.55f;
    float endSize = 1.0f;
    float endOpacity = 0.0f;
    float emissive = 1.0f;
    float beamLength = 4.0f;
    float ringRadius = 1.0f;
    float spin = 0.0f;
    float softness = 0.0f;
    float jitter = 1.0f;
    bool collidesWithFloor = false;
    std::array<float, 3> endTint{1.0f, 1.0f, 1.0f};

    /// @brief 保存前後の差分判定に用いる
    bool operator==(const EffectParticleSettings &) const = default;
};

/// @brief 保存・Play 通信・描画の各境界で非有限値と過大な係数を拒否する
[[nodiscard]] constexpr bool is_valid_effect_particle_settings(const EffectParticleSettings &a_value) noexcept
{
    for (const float channel : a_value.endTint)
    {
        if (!(channel >= 0.0f && channel <= 1.0f))
        {
            return false;
        }
    }
    return a_value.gravity >= -1000 && a_value.gravity <= 1000 && a_value.spread >= 0 && a_value.spread <= 10 &&
           a_value.endSize >= 0 && a_value.endSize <= 100 && a_value.endOpacity >= 0 && a_value.endOpacity <= 1 &&
           a_value.emissive >= 0 && a_value.emissive <= 1000 && a_value.beamLength >= 0.001f &&
           a_value.beamLength <= 10000 && a_value.ringRadius >= 0.001f && a_value.ringRadius <= 10000 &&
           a_value.spin >= -1000 && a_value.spin <= 1000 && a_value.softness >= 0 && a_value.softness <= 1 &&
           a_value.jitter >= 0 && a_value.jitter <= 1;
}

/// @brief ほかの Emitter の粒子から放出を受けるタイミング。None は自身の再生設定を使用する
enum class EffectTrigger : std::uint32_t
{
    None,
    Spawn,
    Death,
    Collision
};

// 保存設定、描画抽出、Play 通信、GPU が共有するシーン全体の粒子上限
inline constexpr std::uint32_t k_maxViewEffectParticles = 262'144;
inline constexpr std::uint32_t k_maxEffectAtlasSide = 256;
inline constexpr std::uint32_t k_maxEffectSegments = 64;
inline constexpr std::uint32_t k_maxEffectChildCount = 4096;
inline constexpr std::uint32_t k_maxEffectPriority = 255;
inline constexpr float k_maxEffectDistance = 1'000'000.0f;

/// @brief 旧形式では全項目を既定値にする。距離による制限は 0 で無効
struct EffectAdvancedSettings final
{
    bool worldSpace = false;

    std::uint32_t columns = 1;
    std::uint32_t rows = 1;
    float fps = 0.0f;
    bool loopAtlas = true;

    bool depthCollision = false;
    float restitution = 0.5f;
    std::uint32_t eventSource = 0;
    EffectTrigger trigger = EffectTrigger::None;
    std::uint32_t childCount = 1;

    float trailSeconds = 0.3f;
    std::uint32_t segments = 2;
    float beamNoise = 0.0f;
    float beamFrequency = 4.0f;
    float endWidth = 1.0f;

    float softDistance = 0.0f;
    float distortion = 0.0f;
    float lighting = 0.0f;

    float lodStart = 0.0f;
    float lodEnd = 0.0f;
    float maxDistance = 0.0f;
    float boundsRadius = 0.0f;
    std::uint32_t priority = 0;

    /// @brief 編集履歴と旧形式で保存できるかの判定に用いる
    bool operator==(const EffectAdvancedSettings &) const = default;
};

/// @brief GPU の分割数・数値範囲を検査する。参照 ID の存在と循環は Asset 全体で検証する
[[nodiscard]] constexpr bool is_valid_effect_advanced_settings(const EffectAdvancedSettings &a_value) noexcept
{
    const bool validLod = (a_value.lodStart == 0 && a_value.lodEnd == 0) ||
                          (a_value.lodStart >= 0 && a_value.lodStart < a_value.lodEnd &&
                           a_value.lodEnd <= k_maxEffectDistance);
    return a_value.columns >= 1 && a_value.columns <= k_maxEffectAtlasSide && a_value.rows >= 1 &&
           a_value.rows <= k_maxEffectAtlasSide && a_value.fps >= 0 && a_value.fps <= 1000 &&
           a_value.restitution >= 0 && a_value.restitution <= 1 && a_value.trigger <= EffectTrigger::Collision &&
           (a_value.trigger == EffectTrigger::None) == (a_value.eventSource == 0) &&
           a_value.childCount >= 1 && a_value.childCount <= k_maxEffectChildCount &&
           a_value.trailSeconds >= 0.001f && a_value.trailSeconds <= 60 && a_value.segments >= 1 &&
           a_value.segments <= k_maxEffectSegments && a_value.beamNoise >= 0 && a_value.beamNoise <= 100 &&
           a_value.beamFrequency >= 0 && a_value.beamFrequency <= 100 && a_value.endWidth >= 0 &&
           a_value.endWidth <= 100 && a_value.softDistance >= 0 && a_value.softDistance <= 1000 &&
           a_value.distortion >= 0 && a_value.distortion <= 1 && a_value.lighting >= 0 && a_value.lighting <= 1 &&
           validLod && a_value.maxDistance >= 0 && a_value.maxDistance <= k_maxEffectDistance &&
           a_value.boundsRadius >= 0 && a_value.boundsRadius <= k_maxEffectDistance &&
           a_value.priority <= k_maxEffectPriority;
}

/// @brief 制作用の表示設定。製品の Effect に保存しない
struct EffectPreviewSettings final
{
    std::uint32_t floorMode = 0;
    std::array<float, 3> background{0.02f, 0.03f, 0.04f};
    std::array<float, 3> floorColor{0.08f, 0.08f, 0.08f};
    float gridSpacing = 1.0f;
    float bloom = 0.0f;
    float ambient = 1.0f;
};
} // namespace cue

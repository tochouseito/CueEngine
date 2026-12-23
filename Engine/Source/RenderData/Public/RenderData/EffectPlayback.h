#pragma once

#include <cmath>
#include <cstdint>

namespace cue
{
inline constexpr float k_maxEffectPlaybackTime = 60.0f;
inline constexpr std::uint32_t k_maxEffectEmissionRate = 65'536;
inline constexpr float k_minEffectLoopPeriod = 1.0f / k_maxEffectEmissionRate;

/// @brief Asset と描画 Snapshot が共有する Emitter の再生時刻。時間の単位は秒
struct EffectPlayback final
{
    // Delay は再生開始時の一度だけ適用する。Loop の周期はその後の放出時間と一致する
    float startDelay = 0.0f;
    float emissionDuration = 0.0f;
    // 0 は同時放出を表す。正の値は一秒あたりの放出数
    std::uint32_t emissionRate = 0;
    bool isLooping = false;

    /// @brief 保存済み設定や旧形式の既定値と比較する
    [[nodiscard]] bool operator==(const EffectPlayback &) const noexcept = default;
};

/// @brief CPU と GPU が共通に扱える有限の範囲と、一周期の放出間隔を保証する
[[nodiscard]] constexpr bool is_valid_effect_playback(const EffectPlayback &a_playback) noexcept
{
    if (!(0.0f <= a_playback.startDelay && a_playback.startDelay <= k_maxEffectPlaybackTime) ||
        !(0.0f <= a_playback.emissionDuration && a_playback.emissionDuration <= k_maxEffectPlaybackTime) ||
        a_playback.emissionRate > k_maxEffectEmissionRate)
    {
        return false;
    }
    if (a_playback.emissionRate != 0)
    {
        return a_playback.emissionDuration >= 1.0f / static_cast<float>(a_playback.emissionRate);
    }
    return a_playback.isLooping ? a_playback.emissionDuration >= k_minEffectLoopPeriod
                               : a_playback.emissionDuration == 0.0f;
}

/// @brief 単発・連続放出では残存粒子も含む終端、Loop では最初の周期の終端を返す
/// 検証済みの設定と正の粒子寿命を渡す
[[nodiscard]] constexpr float effect_playback_end(const EffectPlayback &a_playback, float a_lifetime) noexcept
{
    return a_playback.startDelay + a_playback.emissionDuration + (a_playback.isLooping ? 0.0f : a_lifetime);
}

/// @brief 放出時間内に等間隔で生まれる粒子数を求める。検証済みの連続放出設定を渡す
[[nodiscard]] inline std::uint32_t effect_emission_count(const EffectPlayback &a_playback) noexcept
{
    return static_cast<std::uint32_t>(
        std::ceil(a_playback.emissionDuration * static_cast<float>(a_playback.emissionRate)));
}

/// @brief 粒子の並びを繰り返す周期を求める。検証済みの Loop 設定を渡す
/// 連続放出では設定された間隔を保つため、Timeline の境界から次の放出まで端数を繰り越す
[[nodiscard]] inline double effect_loop_sample_period(const EffectPlayback &a_playback) noexcept
{
    return a_playback.emissionRate == 0 ? a_playback.emissionDuration
                                       : double(effect_emission_count(a_playback)) / a_playback.emissionRate;
}

/// @brief Loop の残存粒子を復元できる範囲で Shader に渡す経過時間を短く保つ
/// 検証済み設定、正の粒子寿命、有限で非負の経過時間を渡す
/// 非 Loop の場合は effect_playback_end() までをサンプルする
[[nodiscard]] inline float effect_playback_sample_age(const EffectPlayback &a_playback, float a_lifetime,
                                                      double a_elapsed) noexcept
{
    if (!a_playback.isLooping || a_elapsed <= a_playback.startDelay)
    {
        return static_cast<float>(a_elapsed);
    }
    const double period = effect_loop_sample_period(a_playback);
    const double sinceStart = a_elapsed - a_playback.startDelay;
    const double history = std::ceil(a_lifetime / period) * period;
    if (sinceStart < history)
    {
        return static_cast<float>(a_elapsed);
    }
    return static_cast<float>(a_playback.startDelay + history + std::fmod(sinceStart, period));
}
} // namespace cue

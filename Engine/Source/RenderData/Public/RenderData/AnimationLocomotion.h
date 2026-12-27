#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace cue
{
/// @brief Run より高速な移動状態。入口と出口を分け、しきい値付近での振動を防ぐ
struct AnimationSpeedState final
{
    std::uint16_t clip = 0;
    float enterSpeed = 0.0f;
    float exitRatio = 1.0f;
    float transitionSeconds = -1.0f;

    [[nodiscard]] bool operator==(const AnimationSpeedState &) const noexcept = default;
};

/// @brief Idle・Walk・Run を先頭に持つ移動速度の一次元グラフ。旧 Scene は追加設定を持たない
struct AnimationLocomotion final
{
    std::array<std::uint16_t, 3> clips{0, 1, 2};
    float walkSpeed = 0.1f;
    float runSpeed = 3.0f;
    float blendSeconds = 0.2f;
    bool synchronizeStride = false;

    // 更新時や Preview でヒープ確保しない。移動状態を最大 8 個まで持つ
    std::array<float, 2> exitRatios{1.0f, 1.0f};
    std::array<float, 2> blendWeights{1.0f, 1.0f};
    std::array<float, 3> transitions{-1.0f, -1.0f, -1.0f};
    std::array<AnimationSpeedState, 5> extraStates{};
    std::size_t extraCount = 0;

    /// @brief 速度と前の状態から次のノードを選ぶ。複数段をまたぐ速度変化にも対応する
    [[nodiscard]] std::size_t select_state(std::size_t a_current, float a_speed) const noexcept
    {
        auto next = a_current;
        while (next > 0 && a_speed < state(next).enterSpeed * state(next).exitRatio)
        {
            --next;
        }
        while (next + 1 < clips.size() + extraCount && a_speed >= state(next + 1).enterSpeed)
        {
            ++next;
        }
        return next;
    }

    /// @brief 従来のしきい値と Clip の指定をそのままグラフ上の状態として扱う
    [[nodiscard]] AnimationSpeedState state(std::size_t a_index) const noexcept
    {
        if (a_index >= clips.size())
        {
            return extraStates[a_index - clips.size()];
        }
        const auto enter = a_index == 0 ? 0.0f : a_index == 1 ? walkSpeed : runSpeed;
        return {clips[a_index], enter, a_index == 0 ? 1.0f : exitRatios[a_index - 1], transitions[a_index]};
    }

    /// @brief -1 はグラフ共通の遷移時間を使う
    [[nodiscard]] float transition(std::size_t a_index) const noexcept
    {
        const auto seconds = state(a_index).transitionSeconds;
        return seconds < 0.0f ? blendSeconds : seconds;
    }

    /// @brief 位相同期する Walk と Run の影響度を正規化し、両端では片方の姿勢を完全に採用する
    [[nodiscard]] float run_weight(float a_speed) const noexcept
    {
        const auto fraction = std::clamp((a_speed - walkSpeed) / (runSpeed - walkSpeed), 0.0f, 1.0f);
        const auto run = fraction * blendWeights[1];
        return run / ((1.0f - fraction) * blendWeights[0] + run);
    }

    /// @brief 旧形式で保存できる場合は不要な拡張フィールドを出力しない
    [[nodiscard]] bool uses_graph_settings() const noexcept
    {
        const AnimationLocomotion defaults;
        return extraCount != 0 || exitRatios != defaults.exitRatios || blendWeights != defaults.blendWeights ||
               transitions != defaults.transitions;
    }

    [[nodiscard]] bool operator==(const AnimationLocomotion &) const noexcept = default;
};

/// @brief 入力値が上昇・下降する両方向で状態の順序と有効範囲を検証する
[[nodiscard]] inline bool is_valid_animation_locomotion(const AnimationLocomotion &a_value) noexcept
{
    if (a_value.extraCount > a_value.extraStates.size() || !std::isfinite(a_value.blendSeconds) ||
        a_value.blendSeconds < 0.0f)
    {
        return false;
    }
    for (const float weight : a_value.blendWeights)
    {
        if (!(weight >= 0.01f && weight <= 100.0f))
        {
            return false;
        }
    }
    float previousEnter = -1.0f;
    float previousExit = -1.0f;
    for (std::size_t i = 0; i < a_value.clips.size() + a_value.extraCount; ++i)
    {
        const auto state = a_value.state(i);
        const auto exit = state.enterSpeed * state.exitRatio;
        if (!std::isfinite(state.enterSpeed) || !(state.enterSpeed > previousEnter) ||
            !(state.exitRatio > 0.0f && state.exitRatio <= 1.0f) || !(exit > previousExit) ||
            !std::isfinite(state.transitionSeconds) ||
            (state.transitionSeconds != -1.0f && state.transitionSeconds < 0.0f))
        {
            return false;
        }
        previousEnter = state.enterSpeed;
        previousExit = exit;
    }
    return true;
}
} // namespace cue

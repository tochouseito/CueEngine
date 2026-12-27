#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>
#include <RenderData/AnimationBlend.h>

namespace cue
{
inline constexpr std::size_t k_maxAnimationParameters = 64;
inline constexpr std::size_t k_maxAnimationNameBytes = 96;
inline constexpr std::size_t k_maxAnimationStates = 128;
inline constexpr std::size_t k_maxAnimationTransitions = 512;
inline constexpr std::size_t k_maxAnimationConditions = 16;

enum class AnimationParameterKind : std::uint8_t
{
    Float,
    Int,
    Bool,
    Trigger
};

enum class AnimationComparison : std::uint8_t
{
    Equal,
    NotEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual
};

/// @brief 初期値は実体ごとにコピーする。Int の全域を正確に保持するために double を使う
struct AnimationParameter final
{
    std::string name;
    AnimationParameterKind kind = AnimationParameterKind::Float;
    double initial = 0.0;

    [[nodiscard]] bool operator==(const AnimationParameter &) const noexcept = default;
};

struct AnimationBlendPoint final
{
    std::uint16_t clip = 0;
    float x = 0.0f;
    float y = 0.0f;

    [[nodiscard]] bool operator==(const AnimationBlendPoint &) const noexcept = default;
};

/// @brief Clip は再生周期・イベントの基準。点がある場合は二軸の座標に応じて姿勢を合成する
struct AnimationControllerState final
{
    std::string name;
    std::uint16_t clip = 0;
    float speed = 1.0f;
    bool isLooping = true;
    std::uint16_t xParameter = 0;
    std::uint16_t yParameter = 1;
    std::vector<AnimationBlendPoint> points;

    [[nodiscard]] bool operator==(const AnimationControllerState &) const noexcept = default;
};

struct AnimationCondition final
{
    std::uint16_t parameter = 0;
    AnimationComparison comparison = AnimationComparison::Equal;
    double value = 0.0;

    [[nodiscard]] bool operator==(const AnimationCondition &) const noexcept = default;
};

/// @brief 同じ状態から出る候補は高優先度、同値なら定義順。Exit Time の -1 は無効
struct AnimationTransition final
{
    std::uint16_t from = 0;
    std::uint16_t to = 0;
    float seconds = 0.1f;
    std::int32_t priority = 0;
    bool canInterrupt = true;
    float exitTime = -1.0f;
    std::vector<AnimationCondition> conditions;

    [[nodiscard]] bool operator==(const AnimationTransition &) const noexcept = default;
};

/// @brief Scene と複数の Object 間で共有する不変定義。実行値、時計、遷移中の姿勢は含めない
struct AnimationController final
{
    std::string id;
    std::string name;
    std::uint16_t entry = 0;
    std::vector<AnimationParameter> parameters;
    std::vector<AnimationControllerState> states;
    std::vector<AnimationTransition> transitions;

    [[nodiscard]] bool operator==(const AnimationController &) const noexcept = default;
};

/// @brief データ読込と Script の両方で非有限値、分数の Int、二値以外の Bool を拒否する
[[nodiscard]] inline bool is_valid_animation_parameter(AnimationParameterKind a_kind, double a_value) noexcept
{
    switch (a_kind)
    {
    case AnimationParameterKind::Float:
        return std::abs(a_value) <= (std::numeric_limits<float>::max)();
    case AnimationParameterKind::Int:
        return a_value >= (std::numeric_limits<std::int32_t>::min)() &&
               a_value <= (std::numeric_limits<std::int32_t>::max)() && a_value == std::trunc(a_value);
    case AnimationParameterKind::Bool:
    case AnimationParameterKind::Trigger:
        return a_value == 0.0 || a_value == 1.0;
    }
    return false;
}

/// @brief 構成上の参照と数値を検査する。実際の Clip 数は Model 解決時に検査する
[[nodiscard]] inline bool is_valid_animation_controller(const AnimationController &a_controller) noexcept
{
    const auto &parameters = a_controller.parameters;
    const auto &states = a_controller.states;
    const auto validName = [](std::string_view a_name)
    {
        return !a_name.empty() && a_name.size() <= k_maxAnimationNameBytes && is_valid_utf8_text(a_name) &&
               std::ranges::none_of(a_name, [](unsigned char a_char) { return a_char < 32 || a_char == 127; });
    };
    if (!is_valid_uuid_text(a_controller.id) || !validName(a_controller.name) ||
        parameters.size() > k_maxAnimationParameters || states.size() > k_maxAnimationStates ||
        a_controller.entry >= states.size() || a_controller.transitions.size() > k_maxAnimationTransitions)
    {
        return false;
    }
    for (const auto &parameter : parameters)
    {
        if (!validName(parameter.name) || !is_valid_animation_parameter(parameter.kind, parameter.initial) ||
            (parameter.kind == AnimationParameterKind::Trigger && parameter.initial != 0.0) ||
            std::ranges::count(parameters, parameter.name, &AnimationParameter::name) != 1)
        {
            return false;
        }
    }
    for (const auto &state : states)
    {
        if (!validName(state.name) || !(state.speed >= 0.0f && state.speed <= 16.0f) ||
            std::ranges::count(states, state.name, &AnimationControllerState::name) != 1)
        {
            return false;
        }
        if (state.points.empty())
        {
            continue;
        }
        if (state.points.size() < 2 || state.points.size() > k_maxAnimationBlendPoints ||
            state.xParameter >= parameters.size() || state.yParameter >= parameters.size() ||
            state.xParameter == state.yParameter ||
            parameters[state.xParameter].kind != AnimationParameterKind::Float ||
            parameters[state.yParameter].kind != AnimationParameterKind::Float)
        {
            return false;
        }
        for (const auto &point : state.points)
        {
            if (!std::isfinite(point.x) || !std::isfinite(point.y) ||
                std::ranges::count_if(state.points, [&](const auto &a_other)
                {
                    return point.x == a_other.x && point.y == a_other.y;
                }) != 1)
            {
                return false;
            }
        }
    }
    for (const auto &edge : a_controller.transitions)
    {
        if (edge.from >= states.size() || edge.to >= states.size() || edge.from == edge.to ||
            !std::isfinite(edge.seconds) || edge.seconds < 0.0f ||
            !(edge.exitTime == -1.0f || (edge.exitTime >= 0.0f && edge.exitTime <= 1.0f)) ||
            edge.conditions.size() > k_maxAnimationConditions)
        {
            return false;
        }
        for (const auto &condition : edge.conditions)
        {
            if (condition.parameter >= parameters.size() || condition.comparison > AnimationComparison::GreaterEqual ||
                !is_valid_animation_parameter(parameters[condition.parameter].kind, condition.value))
            {
                return false;
            }
        }
    }
    return true;
}
} // namespace cue

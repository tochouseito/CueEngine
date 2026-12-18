#include <Script/InputActionMap.h>

#include <algorithm>
#include <new>
#include <type_traits>
#include <utility>

namespace cue
{
namespace
{
/// @brief 列挙値を検証し、未知の物理入力が設定に入らないようにする
[[nodiscard]] bool is_valid(const inputActionControl &a_control) noexcept
{
    return std::visit([](auto a_code)
    {
        if constexpr (std::is_same_v<decltype(a_code), GamepadBinding>)
        {
            return a_code.slot < k_gamepadCount && a_code.control < GamepadControlCode::Count;
        }
        else
        {
            return a_code < decltype(a_code)::Count;
        }
    }, a_control);
}

/// @brief 一つの入力割当に対応する Snapshot の値を保持する
struct ControlState final
{
    float delta = 0.0f;
    bool isDown = false;
    bool wasPressed = false;
    bool wasReleased = false;
    float axis = 0.0f;
};

/// @brief Key / Button の状態を既存の入力 Snapshot から読み取る
template <typename Button>
[[nodiscard]] ControlState read_control(const GameInputFrame &a_input, Button a_control) noexcept
{
    return {0.0f, a_input.is_down(a_control), a_input.was_pressed(a_control), a_input.was_released(a_control)};
}

/// @brief アナログ値は保持型の軸に、Button は既存の押下・解放判定に渡す
[[nodiscard]] ControlState read_control(const GameInputFrame &a_input, GamepadBinding a_binding) noexcept
{
    const auto &pad = a_input.gamepads[a_binding.slot];
    const auto index = static_cast<std::size_t>(a_binding.control);
    if (index >= k_gamepadButtonCount)
    {
        return {.axis = pad.axes[index - k_gamepadButtonCount]};
    }
    const auto flags = pad.buttons[index];
    return {0.0f, (flags & k_inputDown) != 0, (flags & k_inputPressed) != 0, (flags & k_inputReleased) != 0};
}

/// @brief Mouse の符号付き差分を読み取り、Wheel は目盛数に変換する
[[nodiscard]] ControlState read_control(const GameInputFrame &a_input, GameMouseAxis a_axis) noexcept
{
    switch (a_axis)
    {
    case GameMouseAxis::DeltaX:
        return {static_cast<float>(a_input.mouseDeltaX)};
    case GameMouseAxis::DeltaY:
        return {static_cast<float>(a_input.mouseDeltaY)};
    case GameMouseAxis::WheelX:
        return {static_cast<float>(a_input.wheelX) / k_inputWheelNotch};
    case GameMouseAxis::WheelY:
        return {static_cast<float>(a_input.wheelY) / k_inputWheelNotch};
    case GameMouseAxis::Count:
        return {};
    }
    return {};
}
} // namespace

Result<void> InputActionMap::set_bindings(std::string_view a_action, std::span<const InputActionBinding> a_bindings)
{
    if (a_action.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "InputActionMap.action"});
    }
    for (std::size_t index = 0; index < a_bindings.size(); ++index)
    {
        const auto &binding = a_bindings[index];
        const auto contribution = binding.contribution;
        if (!is_valid(binding.control) || !math::is_finite(contribution) ||
            contribution.x < -1.0f || contribution.x > 1.0f || contribution.y < -1.0f || contribution.y > 1.0f ||
            std::ranges::any_of(a_bindings.first(index), [&](const InputActionBinding &a_previous)
                                { return a_previous.control == binding.control; }))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "InputActionMap.binding"});
        }
    }
    try
    {
        // 新しい配列が完成してから置換し、確保に失敗しても古い割当を保持する
        m_bindings.insert_or_assign(std::string(a_action),
                                    std::vector<InputActionBinding>(a_bindings.begin(), a_bindings.end()));
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "InputActionMap.allocation"});
    }
}

Result<void> InputActionMap::set_bindings(std::string_view a_action,
                                         std::initializer_list<InputActionBinding> a_bindings)
{
    return set_bindings(a_action, std::span(a_bindings.begin(), a_bindings.size()));
}

Result<void> InputActionMap::rebind(std::string_view a_action, std::size_t a_slot, inputActionControl a_control)
{
    const auto action = m_bindings.find(a_action);
    if (action == m_bindings.end() || a_slot >= action->second.size() || !is_valid(a_control))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "InputActionMap.rebind"});
    }
    auto &bindings = action->second;
    for (std::size_t index = 0; index < bindings.size(); ++index)
    {
        if (index != a_slot && bindings[index].control == a_control)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "InputActionMap.binding"});
        }
    }
    bindings[a_slot].control = a_control;
    return Result<void>::success();
}

Result<InputActionState> InputActionMap::read(std::string_view a_action, const GameInputFrame &a_input) const
{
    const auto action = m_bindings.find(a_action);
    if (action == m_bindings.end())
    {
        return Result<InputActionState>::failure({ErrorCategory::InvalidArgument, "InputActionMap.unknown_action"});
    }
    InputActionState result;
    if (!a_input.isCaptured)
    {
        return Result<InputActionState>::success(result);
    }
    math::float2 positive;
    math::float2 negative;
    math::float2 delta;
    bool wasContinuouslyHeld = false;
    for (const auto &binding : action->second)
    {
        const auto state = std::visit([&](auto a_control) { return read_control(a_input, a_control); }, binding.control);
        delta += binding.contribution * state.delta;
        const auto contribution = binding.contribution * (state.isDown ? 1.0f : state.axis);
        positive.x = std::max(positive.x, contribution.x);
        positive.y = std::max(positive.y, contribution.y);
        negative.x = std::min(negative.x, contribution.x);
        negative.y = std::min(negative.y, contribution.y);
        if (state.isDown)
        {
            result.isDown = true;
        }
        wasContinuouslyHeld |= state.isDown && !state.wasPressed && !state.wasReleased;
        result.wasPressed |= state.wasPressed;
        result.wasReleased |= state.wasReleased;
    }
    result.value = positive + negative + delta;
    if (wasContinuouslyHeld)
    {
        // 別の割当の押下や解放で、保持中の同じ Action が途切れないようにする
        result.wasPressed = false;
        result.wasReleased = false;
    }
    return Result<InputActionState>::success(result);
}
} // namespace cue

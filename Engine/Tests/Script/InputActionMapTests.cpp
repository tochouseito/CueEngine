#include <Script/InputActionMap.h>

#include <cstdio>
#include <limits>

namespace
{
#define CUE_ACTION_CHECK(...)                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Input Action check failed at %d: %s\n", __LINE__, #__VA_ARGS__);                      \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 別割当では同方向が二重に加算されず、逆方向は相殺されることを確認する
int test_signed_axes()
{
    cue::InputActionMap actions;
    CUE_ACTION_CHECK(actions.set_bindings("Move", {{cue::GameKey::A, {-1.0f, 0.0f}}, {cue::GameKey::D, {1.0f, 0.0f}},
                                                   {cue::GameKey::Right, {1.0f, 0.0f}}, {cue::GameKey::W, {0.0f, 1.0f}}})
                         .has_value());
    cue::GameInputState input;
    input.set_captured(true);
    input.set_key(cue::GameKey::D, true);
    input.set_key(cue::GameKey::Right, true);
    input.set_key(cue::GameKey::W, true);
    auto frame = input.take_frame();
    auto state = actions.read("Move", frame);
    CUE_ACTION_CHECK(state.has_value() && state.try_value()->value == cue::math::float2{1.0f, 1.0f});
    CUE_ACTION_CHECK(state.try_value()->isDown && state.try_value()->wasPressed);

    input.set_key(cue::GameKey::A, true);
    frame = input.take_frame();
    state = actions.read("Move", frame);
    CUE_ACTION_CHECK(state.has_value() && state.try_value()->value == cue::math::float2{0.0f, 1.0f});
    input.set_captured(false);
    state = actions.read("Move", input.take_frame());
    CUE_ACTION_CHECK(state.has_value() && state.try_value()->value == cue::math::float2{} && !state.try_value()->isDown);
    return 0;
}

/// @brief 別割当を保持中は Action が継続し、同じ Tick 内での短い押下と解放も残ることを確認する
int test_button_phases()
{
    cue::InputActionMap actions;
    CUE_ACTION_CHECK(actions.set_bindings("Jump", {{cue::GameKey::Space}, {cue::GameMouseButton::Right}}).has_value());
    cue::GameInputState input;
    input.set_captured(true);
    input.set_key(cue::GameKey::Space, true);
    auto state = actions.read("Jump", input.take_frame());
    CUE_ACTION_CHECK(state.has_value() && state.try_value()->isDown && state.try_value()->wasPressed);

    input.set_button(cue::GameMouseButton::Right, true);
    state = actions.read("Jump", input.take_frame());
    CUE_ACTION_CHECK(state.has_value() && state.try_value()->isDown && !state.try_value()->wasPressed);
    input.set_key(cue::GameKey::Space, false);
    state = actions.read("Jump", input.take_frame());
    CUE_ACTION_CHECK(state.has_value() && state.try_value()->isDown && !state.try_value()->wasReleased);
    input.set_button(cue::GameMouseButton::Right, false);
    state = actions.read("Jump", input.take_frame());
    CUE_ACTION_CHECK(state.has_value() && !state.try_value()->isDown && state.try_value()->wasReleased);

    input.set_key(cue::GameKey::Space, true);
    input.set_key(cue::GameKey::Space, false);
    state = actions.read("Jump", input.take_frame());
    CUE_ACTION_CHECK(state.has_value() && !state.try_value()->isDown && state.try_value()->wasPressed &&
                     state.try_value()->wasReleased);
    return 0;
}

/// @brief 再割当で符号を保持し、不正設定では前の Action が使い続けられることを確認する
int test_rebinding()
{
    cue::InputActionMap actions;
    CUE_ACTION_CHECK(actions.set_bindings("MoveX", {{cue::GameKey::A, {-1.0f, 0.0f}}}).has_value());
    CUE_ACTION_CHECK(actions.rebind("MoveX", 0, cue::GameKey::Left).has_value());
    CUE_ACTION_CHECK(!actions.rebind("MoveX", 1, cue::GameKey::Right).has_value());
    CUE_ACTION_CHECK(!actions.rebind("MoveX", 0, cue::GameKey::Count).has_value());
    CUE_ACTION_CHECK(!actions.set_bindings("MoveX", {{cue::GameKey::Right}, {cue::GameKey::Right}}).has_value());
    const auto invalid = std::numeric_limits<float>::quiet_NaN();
    CUE_ACTION_CHECK(!actions.set_bindings("MoveX", {{cue::GameKey::Right, {invalid, 0.0f}}}).has_value());

    cue::GameInputState input;
    input.set_captured(true);
    input.set_key(cue::GameKey::A, true);
    auto state = actions.read("MoveX", input.take_frame());
    CUE_ACTION_CHECK(state.has_value() && !state.try_value()->isDown);
    input.set_key(cue::GameKey::Left, true);
    const auto frame = input.take_frame();
    state = actions.read("MoveX", frame);
    CUE_ACTION_CHECK(state.has_value() && state.try_value()->value.x == -1.0f && state.try_value()->wasPressed);
    CUE_ACTION_CHECK(!actions.read("Unknown", frame).has_value());
    CUE_ACTION_CHECK(actions.set_bindings("MoveX", {}).has_value());
    state = actions.read("MoveX", frame);
    CUE_ACTION_CHECK(state.has_value() && !state.try_value()->isDown);
    return 0;
}

/// @brief Mouse 差分と Wheel を Action から繰り返し読め、次の Tick には持ち越さないことを確認する
int test_mouse_delta()
{
    cue::InputActionMap actions;
    CUE_ACTION_CHECK(actions.set_bindings("Look", {{cue::GameMouseAxis::DeltaX, {0.5f, 0.0f}},
                                                   {cue::GameMouseAxis::DeltaY, {0.0f, -1.0f}}})
                         .has_value());
    CUE_ACTION_CHECK(actions.set_bindings("Zoom", {{cue::GameMouseAxis::WheelY}}).has_value());
    cue::GameInputState input;
    input.set_captured(true);
    input.add_motion(30, -12);
    input.add_wheel(0, -2 * cue::k_inputWheelNotch);
    const auto frame = input.take_frame();
    auto look = actions.read("Look", frame);
    auto zoom = actions.read("Zoom", frame);
    CUE_ACTION_CHECK(look.has_value() && look.try_value()->value == cue::math::float2{15.0f, 12.0f});
    CUE_ACTION_CHECK(zoom.has_value() && zoom.try_value()->value.x == -2.0f && !zoom.try_value()->isDown);
    auto repeated = actions.read("Look", frame);
    CUE_ACTION_CHECK(repeated.has_value() && repeated.try_value()->value == look.try_value()->value);
    look = actions.read("Look", input.take_frame());
    CUE_ACTION_CHECK(look.has_value() && look.try_value()->value == cue::math::float2{});
    return 0;
}
/// @brief Controller Slot とアナログ値を分離し、IPC と同じ合成で切断時の解放を一度だけ返す
int test_gamepad()
{
    cue::InputActionMap actions;
    using cue::GamepadControlCode;
    CUE_ACTION_CHECK(actions.set_bindings("Aim", {
        {cue::GamepadBinding{1, GamepadControlCode::RightX}, {1, 0}},
        {cue::GamepadBinding{1, GamepadControlCode::RightY}, {0, 1}}}).has_value());
    CUE_ACTION_CHECK(actions.set_bindings("Fire", {{cue::GamepadBinding{1, GamepadControlCode::R2}}}).has_value());
    cue::GameInputState capture, receiver;
    capture.set_captured(true);
    capture.set_gamepad(0, true, 0, {0, 0, 1, 1, 0, 0});
    capture.set_gamepad(1, true, 1u << static_cast<unsigned>(GamepadControlCode::R2), {0, 0, -0.25f, 0.5f, 0, 1});
    receiver.merge(capture.take_frame());
    auto input = receiver.take_frame();
    const auto aim = actions.read("Aim", input);
    auto fire = actions.read("Fire", input);
    CUE_ACTION_CHECK(aim.has_value() && aim.try_value()->value == cue::math::float2{-0.25f, 0.5f});
    CUE_ACTION_CHECK(fire.has_value() && fire.try_value()->wasPressed && fire.try_value()->isDown);
    capture.set_gamepad(1, false, 0, {});
    receiver.merge(capture.take_frame());
    input = receiver.take_frame();
    fire = actions.read("Fire", input);
    CUE_ACTION_CHECK(fire.has_value() && fire.try_value()->wasReleased && !fire.try_value()->isDown);
    fire = actions.read("Fire", receiver.take_frame());
    CUE_ACTION_CHECK(fire.has_value() && !fire.try_value()->wasReleased && !fire.try_value()->isDown);
    return 0;
}
} // namespace

/// @brief 入力 Snapshot 上の部品だけで Action の割当、再割当、値評価を確認する
int main()
{
    for (const auto test : {test_signed_axes, test_button_phases, test_rebinding, test_mouse_delta, test_gamepad})
    {
        if (const auto result = test(); result != 0)
        {
            return result;
        }
    }
    return 0;
}

#include <Platform/Windows/WindowsGameInput.h>

#include <cstdio>
#include <limits>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <Platform/Windows/WindowsPlatform.h>

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Game input test failed at line %d: %s\n", __LINE__, #__VA_ARGS__);                    \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

/// @brief フォーカス変更をまたがない範囲で一時入力を合成し、次回更新では保持だけを返す
int test_merge_and_capture()
{
    cue::GameInputState editor;
    cue::GameInputState play;
    editor.set_captured(true);
    editor.set_key(cue::GameKey::W, true);
    editor.set_key(cue::GameKey::Space, true);
    editor.set_pointer(0.25f, 0.5f);
    editor.set_button(cue::GameMouseButton::Left, true);
    editor.add_motion(7, -4);
    play.merge(editor.take_frame());
    editor.set_key(cue::GameKey::Space, false);
    editor.set_button(cue::GameMouseButton::Right, true);
    editor.set_pointer(0.5f, 0.75f);
    editor.add_motion(6, 3);
    editor.add_wheel(-60, cue::k_inputWheelNotch);
    play.merge(editor.take_frame());
    const auto first = play.take_frame();
    CHECK(first.isCaptured && first.is_down(cue::GameKey::W) && first.was_pressed(cue::GameKey::W));
    CHECK(first.was_pressed(cue::GameKey::Space) && first.was_released(cue::GameKey::Space) &&
          !first.is_down(cue::GameKey::Space));
    CHECK(first.is_down(cue::GameMouseButton::Right) && first.was_pressed(cue::GameMouseButton::Right));
    CHECK(first.mouseDeltaX == 13 && first.mouseDeltaY == -1 && first.wheelX == -60 && first.wheelY == 120);
    CHECK(first.hasPointer && first.pointerX == 0.5f && first.pointerY == 0.75f);
    CHECK(first.hasPointerPress && first.pointerPressX == 0.25f && first.pointerPressY == 0.5f);

    const auto second = play.take_frame();
    CHECK(second.is_down(cue::GameKey::W) && !second.was_pressed(cue::GameKey::W) &&
          !second.was_released(cue::GameKey::Space) && second.mouseDeltaX == 0 && second.wheelY == 0);
    CHECK(second.hasPointer && second.pointerX == first.pointerX && second.pointerY == first.pointerY);
    CHECK(!second.hasPointerPress);

    editor.set_key(cue::GameKey::A, true);
    play.merge(editor.take_frame());
    editor.set_captured(false);
    editor.set_captured(true);
    editor.set_key(cue::GameKey::D, true);
    play.merge(editor.take_frame());
    const auto after = play.take_frame();
    CHECK(after.didReset && after.isCaptured && after.is_down(cue::GameKey::D) &&
          !after.is_down(cue::GameKey::W) && !after.was_pressed(cue::GameKey::A) &&
          !after.is_down(cue::GameMouseButton::Right) && !after.hasPointer);
    play.set_pointer(-0.1f, 0.5f);
    CHECK(!play.take_frame().hasPointer);
    play.add_motion((std::numeric_limits<std::int32_t>::max)(), (std::numeric_limits<std::int32_t>::min)());
    play.add_motion(10, -10);
    const auto saturated = play.take_frame();
    CHECK(saturated.mouseDeltaX == (std::numeric_limits<std::int32_t>::max)() &&
          saturated.mouseDeltaY == (std::numeric_limits<std::int32_t>::min)());
    return 0;
}

/// @brief Native 入力の値と Focus 復帰時の Auto Repeat を検証する
int test_windows_messages()
{
    using cue::GameKey;
    using cue::GameMouseButton;
    cue::WindowsGameInput adapter;
    const auto handle = [&](UINT a_message, WPARAM a_wparam = 0, LPARAM a_lparam = 0)
    {
        adapter.handle({nullptr, a_message, a_wparam, a_lparam});
    };
    adapter.set_captured(true);
    handle(WM_KEYDOWN, 'W');
    handle(WM_KEYDOWN, 'W', 1u << 30u);
    handle(WM_SYSKEYDOWN, VK_MENU, 1u << 24u);
    handle(WM_LBUTTONDOWN);
    handle(WM_MOUSEMOVE, 0, MAKELPARAM(10, 110));
    handle(WM_MOUSEMOVE, 0, MAKELPARAM(20, 106));
    handle(WM_MOUSEWHEEL, MAKEWPARAM(0, 120));
    handle(WM_MOUSEHWHEEL, MAKEWPARAM(0, -120));
    const auto pressed = adapter.take_frame();
    CHECK(pressed.was_pressed(GameKey::W) && pressed.was_pressed(GameKey::RightAlt) &&
          pressed.is_down(GameMouseButton::Left));
    CHECK(pressed.mouseDeltaX == 10 && pressed.mouseDeltaY == -4 && pressed.wheelY == 120 && pressed.wheelX == -120);
    handle(WM_LBUTTONUP);
    handle(WM_KEYUP, 'W');
    const auto released = adapter.take_frame();
    CHECK(released.was_released(GameMouseButton::Left) && released.was_released(GameKey::W));

    handle(WM_KEYDOWN, 'D');
    handle(WM_KILLFOCUS);
    const auto lost = adapter.take_frame();
    CHECK(!lost.isCaptured && lost.didReset && !lost.is_down(GameKey::D) && !lost.is_down(GameKey::RightAlt));
    adapter.set_captured(true);
    handle(WM_KEYDOWN, 'D', 1u << 30u);
    handle(WM_MOUSEMOVE, 0, MAKELPARAM(50, 50));
    const auto restored = adapter.take_frame();
    CHECK(restored.isCaptured && restored.mouseDeltaX == 0 && !restored.is_down(GameKey::D));
    handle(WM_KEYDOWN, 'D');
    CHECK(adapter.take_frame().was_pressed(GameKey::D));
    return 0;
}
} // namespace

/// @brief 入力の蓄積・合成と Windows Message の変換を Window なしで検証する
int main()
{
    if (const auto result = test_merge_and_capture(); result != 0)
    {
        return result;
    }
    return test_windows_messages();
}

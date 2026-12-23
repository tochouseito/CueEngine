#include <Platform/Windows/WindowsGameInput.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <Platform/Windows/WindowsPlatform.h>

#include "WindowsDeviceInput.h"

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
/// @brief 同じキー、異なるマウス移動、切断後のハンドル再利用を OS 取得後の経路で検証する
int test_device_frames()
{
    using namespace cue;
    detail::WindowsDeviceInput devices;
    int handles[4]{};
    devices.set_captured(true);
    for (int i = 0; i < 4; ++i)
    {
        devices.connect(&handles[i], i < 2 ? RIM_TYPEKEYBOARD : RIM_TYPEMOUSE);
    }
    RAWINPUT key{};
    key.header.dwType = RIM_TYPEKEYBOARD;
    key.data.keyboard.VKey = 'W';
    key.header.hDevice = &handles[0];
    devices.packet(key);
    key.header.hDevice = &handles[1];
    devices.packet(key);
    key.data.keyboard.Flags = RI_KEY_BREAK;
    devices.packet(key);

    RAWINPUT mouse{};
    mouse.header.dwType = RIM_TYPEMOUSE;
    mouse.header.hDevice = &handles[2];
    mouse.data.mouse.lLastX = 65;
    mouse.data.mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_DOWN;
    devices.packet(mouse);
    mouse.header.hDevice = &handles[3];
    mouse.data.mouse.lLastX = -45;
    mouse.data.mouse.usButtonFlags = RI_MOUSE_RIGHT_BUTTON_DOWN;
    devices.packet(mouse);
    const auto initial = devices.take_frames();
    CHECK(initial.has_value() && initial.try_value()->size() == 4);
    const auto &frames = *initial.try_value();
    CHECK(frames[0].id != frames[1].id && frames[2].id != frames[3].id);
    CHECK(frames[0].input.is_down(GameKey::W) && !frames[1].input.is_down(GameKey::W));
    CHECK(frames[1].input.was_released(GameKey::W) && frames[0].didConnect);
    CHECK(frames[2].input.mouseDeltaX == 65 && frames[2].input.is_down(GameMouseButton::Left));
    CHECK(frames[3].input.mouseDeltaX == -45 && frames[3].input.is_down(GameMouseButton::Right) &&
          !frames[3].input.is_down(GameMouseButton::Left));
    devices.disconnect(&handles[0]);
    devices.connect(&handles[0], RIM_TYPEKEYBOARD);
    const auto changed = devices.take_frames();
    CHECK(changed.has_value() && changed.try_value()->size() == 5);
    CHECK(!changed.try_value()->front().isConnected && changed.try_value()->back().didConnect &&
          changed.try_value()->back().id != frames[0].id && !changed.try_value()->back().input.is_down(GameKey::W));
    devices.set_captured(false);
    devices.packet(mouse);
    const auto lost = devices.take_frames();
    CHECK(lost.has_value() && lost.try_value()->size() == 4 && !(*lost.try_value())[2].didConnect &&
          !(*lost.try_value())[2].input.is_down(GameMouseButton::Right));
    return 0;
}

/// @brief OS が列挙した実ハンドルに対してテスト用 Packet を入力し、登録時の ID で分離できるか確かめる
int test_registered_packets(HWND a_window)
{
    using namespace cue;
    detail::WindowsDeviceInput devices;
    CHECK(devices.start(a_window).has_value());
    devices.set_captured(true);
    const auto initial = devices.take_frames();
    CHECK(initial.has_value());
    UINT count = 0;
    CHECK(GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != UINT(-1));
    std::vector<RAWINPUTDEVICELIST> list(count);
    const auto actual = GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST));
    CHECK(actual != UINT(-1) && actual <= list.size());
    std::array<HANDLE, 2> keyboards{};
    std::array<HANDLE, 2> mice{};
    std::size_t keyboardCount = 0;
    std::size_t mouseCount = 0;
    for (UINT i = 0; i < actual; ++i)
    {
        if (list[i].dwType == RIM_TYPEKEYBOARD && keyboardCount < keyboards.size())
        {
            keyboards[keyboardCount++] = list[i].hDevice;
        }
        if (list[i].dwType == RIM_TYPEMOUSE && mouseCount < mice.size())
        {
            mice[mouseCount++] = list[i].hDevice;
        }
    }
    if (keyboardCount < keyboards.size() || mouseCount < mice.size())
    {
        std::puts("Raw Input hardware packet check skipped: two keyboard and two mouse handles required");
        return 0;
    }
    for (std::size_t i = 0; i < keyboards.size(); ++i)
    {
        RAWINPUT key{};
        key.header.dwType = RIM_TYPEKEYBOARD;
        key.header.hDevice = keyboards[i];
        key.data.keyboard.VKey = i == 0 ? 'W' : 'D';
        devices.packet(key);
        RAWINPUT mouse{};
        mouse.header.dwType = RIM_TYPEMOUSE;
        mouse.header.hDevice = mice[i];
        mouse.data.mouse.lLastX = i == 0 ? -53 : 41;
        devices.packet(mouse);
    }
    const auto input = devices.take_frames();
    CHECK(input.has_value() && input.try_value()->size() == initial.try_value()->size());
    std::uint64_t firstKeyboard = 0;
    unsigned matched = 0;
    for (const auto &device : *input.try_value())
    {
        const auto connected = std::ranges::find(*initial.try_value(), device.id, &InputDeviceFrame::id);
        CHECK(connected != initial.try_value()->end() && connected->didConnect && !device.didConnect);
        const auto &frame = device.input;
        if (device.kind == InputDeviceKind::Keyboard)
        {
            CHECK(!frame.is_down(GameKey::W) || !frame.is_down(GameKey::D));
            if (frame.was_pressed(GameKey::W))
            {
                firstKeyboard = device.id;
                matched |= 1;
            }
            if (frame.was_pressed(GameKey::D))
            {
                matched |= 2;
            }
        }
        else if (frame.mouseDeltaX == -53)
        {
            matched |= 4;
        }
        else if (frame.mouseDeltaX == 41)
        {
            matched |= 8;
        }
    }
    CHECK(matched == 15 && firstKeyboard != 0);
    // 実機の抜き差しや OS への入力送信はせず、同じハンドルの再到着だけを再現する
    devices.handle({a_window, WM_INPUT_DEVICE_CHANGE, GIDC_REMOVAL, reinterpret_cast<LPARAM>(keyboards[0])});
    devices.handle({a_window, WM_INPUT_DEVICE_CHANGE, GIDC_ARRIVAL, reinterpret_cast<LPARAM>(keyboards[0])});
    const auto change = devices.take_frames();
    CHECK(change.has_value() && change.try_value()->size() == initial.try_value()->size() + 1);
    const auto previous = std::ranges::find(*change.try_value(), firstKeyboard, &InputDeviceFrame::id);
    CHECK(previous != change.try_value()->end() && !previous->isConnected && change.try_value()->back().didConnect &&
          change.try_value()->back().id != firstKeyboard);
    std::puts("Registered hardware handles: 2 keyboards + 2 mice, synthetic packets and reconnect passed");
    return 0;
}

/// @brief 実際の登録と機器一覧の初期通知を確認する。ユーザーのキー入力は採取しない
int test_device_registration()
{
    cue::WindowsGameInput first;
    cue::WindowsGameInput second;
    CHECK(!first.enable_device_input(nullptr).has_value());
    auto window = CreateWindowExW(0, L"STATIC", L"CueInputTest", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                  nullptr, GetModuleHandleW(nullptr), nullptr);
    CHECK(window && first.enable_device_input(window).has_value());
    CHECK(!second.enable_device_input(window).has_value());
    const auto connected = first.take_device_frames();
    CHECK(connected.has_value());
    unsigned mice = 0;
    unsigned keyboards = 0;
    for (const auto &device : *connected.try_value())
    {
        CHECK(device.didConnect && device.isConnected && device.id != 0);
        if (device.kind == cue::InputDeviceKind::Mouse)
        {
            ++mice;
        }
        else
        {
            ++keyboards;
        }
    }
    std::printf("Raw Input devices: %u keyboards, %u mice\n", keyboards, mice);
    first.disable_device_input();
    CHECK(!first.take_device_frames().has_value() && second.enable_device_input(window).has_value());
    second.disable_device_input();
    CHECK(test_registered_packets(window) == 0);
    CHECK(DestroyWindow(window));
    return 0;
}
} // namespace

/// @brief 入力の蓄積・合成と Windows Message の変換、機器別入力の初期化・解除を検証する
int main()
{
    if (const auto result = test_merge_and_capture(); result != 0)
    {
        return result;
    }
    if (const auto result = test_windows_messages(); result != 0)
    {
        return result;
    }
    if (const auto result = test_device_frames(); result != 0)
    {
        return result;
    }
    return test_device_registration();
}

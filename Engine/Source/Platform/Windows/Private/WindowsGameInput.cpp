#include <Platform/Windows/WindowsGameInput.h>

#include <algorithm>
#include <array>
#include <cmath>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <xinput.h>

#include <Foundation/GamePointer.h>
#include <Platform/Windows/WindowsPlatform.h>

#include "WindowsDeviceInput.h"

namespace cue
{
namespace
{
constexpr std::array<WORD, k_gamepadButtonCount - 2> k_gamepadNativeButtons{
    XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
    XINPUT_GAMEPAD_DPAD_UP, XINPUT_GAMEPAD_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_RIGHT,
    XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER, XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB,
    XINPUT_GAMEPAD_START, XINPUT_GAMEPAD_BACK};

/// @brief 円形 Dead Zone を使い、斜め入力の大きさが 1 を超えないようにする
[[nodiscard]] std::array<float, 2> normalized_stick(SHORT a_x, SHORT a_y, float a_deadZone) noexcept
{
    constexpr float k_maxStick = 32767.0f;
    const auto x = static_cast<float>(a_x);
    const auto y = static_cast<float>(a_y);
    const auto magnitude = std::hypot(x, y);
    if (magnitude <= a_deadZone)
    {
        return {};
    }
    const auto length = ((std::min)(k_maxStick, magnitude) - a_deadZone) / (k_maxStick - a_deadZone);
    const auto scale = length / magnitude;
    return {x * scale, y * scale};
}

/// @brief Dead Zone を除いたアナログ Trigger の範囲を 0 から 1 に揃える
[[nodiscard]] float normalized_trigger(BYTE a_value) noexcept
{
    constexpr auto k_threshold = XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
    return a_value > k_threshold ? static_cast<float>(a_value - k_threshold) / (255.0f - k_threshold) : 0.0f;
}

/// @brief 連続した Win32 の範囲を同じ並びのゲーム Key へ移す
[[nodiscard]] GameKey key_offset(GameKey a_first, std::uintptr_t a_offset) noexcept
{
    return static_cast<GameKey>(static_cast<std::uintptr_t>(a_first) + a_offset);
}

/// @brief Key の値と Scan Code を使い、左右 Modifier と Numpad Enter を区別する
[[nodiscard]] GameKey to_game_key(std::uintptr_t a_code, std::intptr_t a_details) noexcept
{
    const auto details = static_cast<std::uintptr_t>(a_details);
    const bool isExtended = (details & (1u << 24u)) != 0;
    if (a_code >= 'A' && a_code <= 'Z')
    {
        return key_offset(GameKey::A, a_code - 'A');
    }
    if (a_code >= '0' && a_code <= '9')
    {
        return key_offset(GameKey::Digit0, a_code - '0');
    }
    if (a_code >= VK_F1 && a_code <= VK_F24)
    {
        return key_offset(GameKey::F1, a_code - VK_F1);
    }
    if (a_code >= VK_NUMPAD0 && a_code <= VK_NUMPAD9)
    {
        return key_offset(GameKey::Numpad0, a_code - VK_NUMPAD0);
    }
    switch (a_code)
    {
    case VK_SPACE: return GameKey::Space;
    case VK_RETURN: return isExtended ? GameKey::NumpadEnter : GameKey::Enter;
    case VK_TAB: return GameKey::Tab;
    case VK_ESCAPE: return GameKey::Escape;
    case VK_BACK: return GameKey::Backspace;
    case VK_LEFT: return GameKey::Left;
    case VK_RIGHT: return GameKey::Right;
    case VK_UP: return GameKey::Up;
    case VK_DOWN: return GameKey::Down;
    case VK_INSERT: return GameKey::Insert;
    case VK_DELETE: return GameKey::Delete;
    case VK_HOME: return GameKey::Home;
    case VK_END: return GameKey::End;
    case VK_PRIOR: return GameKey::PageUp;
    case VK_NEXT: return GameKey::PageDown;
    case VK_SHIFT:
        return MapVirtualKeyW(static_cast<UINT>((details >> 16u) & 0xffu), MAPVK_VSC_TO_VK_EX) == VK_RSHIFT
                   ? GameKey::RightShift : GameKey::LeftShift;
    case VK_LSHIFT: return GameKey::LeftShift;
    case VK_RSHIFT: return GameKey::RightShift;
    case VK_CONTROL: return isExtended ? GameKey::RightControl : GameKey::LeftControl;
    case VK_LCONTROL: return GameKey::LeftControl;
    case VK_RCONTROL: return GameKey::RightControl;
    case VK_MENU: return isExtended ? GameKey::RightAlt : GameKey::LeftAlt;
    case VK_LMENU: return GameKey::LeftAlt;
    case VK_RMENU: return GameKey::RightAlt;
    case VK_LWIN: return GameKey::LeftSuper;
    case VK_RWIN: return GameKey::RightSuper;
    case VK_CAPITAL: return GameKey::CapsLock;
    case VK_NUMLOCK: return GameKey::NumLock;
    case VK_SCROLL: return GameKey::ScrollLock;
    case VK_SNAPSHOT: return GameKey::PrintScreen;
    case VK_PAUSE: return GameKey::Pause;
    case VK_ADD: return GameKey::NumpadAdd;
    case VK_SUBTRACT: return GameKey::NumpadSubtract;
    case VK_MULTIPLY: return GameKey::NumpadMultiply;
    case VK_DIVIDE: return GameKey::NumpadDivide;
    case VK_DECIMAL: return GameKey::NumpadDecimal;
    case VK_OEM_1: return GameKey::Semicolon;
    case VK_OEM_PLUS: return GameKey::Equal;
    case VK_OEM_COMMA: return GameKey::Comma;
    case VK_OEM_MINUS: return GameKey::Minus;
    case VK_OEM_PERIOD: return GameKey::Period;
    case VK_OEM_2: return GameKey::Slash;
    case VK_OEM_3: return GameKey::Grave;
    case VK_OEM_4: return GameKey::LeftBracket;
    case VK_OEM_5: return GameKey::Backslash;
    case VK_OEM_6: return GameKey::RightBracket;
    case VK_OEM_7: return GameKey::Apostrophe;
    default: return GameKey::Count;
    }
}
} // namespace

WindowsGameInput::WindowsGameInput() noexcept = default;
WindowsGameInput::~WindowsGameInput() = default;

Result<void> WindowsGameInput::enable_device_input(void *a_window)
{
    if (m_devices)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Input.devices.already_enabled"});
    }
    try
    {
        auto devices = std::make_unique<detail::WindowsDeviceInput>();
        auto result = devices->start(a_window);
        if (!result.has_value())
        {
            return result;
        }
        devices->set_captured(m_isCaptured);
        m_devices = std::move(devices);
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Input.devices.allocation"});
    }
}

void WindowsGameInput::disable_device_input() noexcept
{
    m_devices.reset();
}

Result<std::vector<InputDeviceFrame>> WindowsGameInput::take_device_frames()
{
    if (!m_devices)
    {
        return Result<std::vector<InputDeviceFrame>>::failure({ErrorCategory::InvalidState, "Input.devices.disabled"});
    }
    return m_devices->take_frames();
}

void WindowsGameInput::set_captured(bool a_isCaptured) noexcept
{
    m_state.set_captured(a_isCaptured);
    if (m_devices)
    {
        m_devices->set_captured(a_isCaptured);
    }
    if (m_isCaptured != a_isCaptured)
    {
        m_lastMouse.reset();
        m_nextGamepadPoll = {};
        m_isCaptured = a_isCaptured;
    }
}

GameInputFrame WindowsGameInput::take_frame() noexcept
{
    if (m_isCaptured)
    {
        const auto now = std::chrono::steady_clock::now();
        for (std::size_t slot = 0; slot < k_gamepadCount; ++slot)
        {
            if (m_nextGamepadPoll[slot] > now)
            {
                continue;
            }
            XINPUT_STATE state{};
            if (XInputGetState(static_cast<DWORD>(slot), &state) != ERROR_SUCCESS)
            {
                // 未接続 Slot を毎 Frame 問い合わせず、接続済み Slot は次回も更新する
                m_nextGamepadPoll[slot] = now + std::chrono::seconds(1);
                m_state.set_gamepad(slot, false, 0, {});
                continue;
            }
            const auto &pad = state.Gamepad;
            std::uint32_t down = 0;
            for (std::size_t index = 0; index < k_gamepadNativeButtons.size(); ++index)
            {
                if ((pad.wButtons & k_gamepadNativeButtons[index]) != 0)
                {
                    down |= 1u << index;
                }
            }
            const auto leftTrigger = normalized_trigger(pad.bLeftTrigger);
            const auto rightTrigger = normalized_trigger(pad.bRightTrigger);
            down |= leftTrigger > 0.0f ? 1u << static_cast<unsigned>(GamepadControlCode::L2) : 0u;
            down |= rightTrigger > 0.0f ? 1u << static_cast<unsigned>(GamepadControlCode::R2) : 0u;
            const auto left = normalized_stick(pad.sThumbLX, pad.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
            const auto right = normalized_stick(pad.sThumbRX, pad.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
            m_state.set_gamepad(slot, true, down, {left[0], left[1], right[0], right[1], leftTrigger, rightTrigger});
        }
    }
    return m_state.take_frame();
}

void WindowsGameInput::handle(const WindowsMessage &a_message) noexcept
{
    if (m_devices && (a_message.message == WM_INPUT || a_message.message == WM_INPUT_DEVICE_CHANGE))
    {
        m_devices->handle(a_message);
        return;
    }
    if (a_message.message == WM_KILLFOCUS || (a_message.message == WM_ACTIVATEAPP && a_message.wParam == 0))
    {
        set_captured(false);
        return;
    }
    if (a_message.message == WM_MOUSELEAVE || a_message.message == WM_CAPTURECHANGED || a_message.message == WM_CANCELMODE)
    {
        m_lastMouse.reset();
        m_state.clear_pointer();
        if (a_message.message == WM_MOUSELEAVE)
        {
            m_tracksMouseLeave = false;
        }
        for (std::uint8_t index = 0; index < static_cast<std::uint8_t>(GameMouseButton::Count); ++index)
        {
            m_state.set_button(static_cast<GameMouseButton>(index), false);
        }
        return;
    }
    if (!m_isCaptured)
    {
        return;
    }

    // Mouse 移動と Button 通知の LPARAM は Client 座標。画面座標を使う Wheel 通知は除く
    if (a_message.message >= WM_MOUSEMOVE && a_message.message <= WM_XBUTTONDBLCLK &&
        a_message.message != WM_MOUSEWHEEL)
    {
        RECT client{};
        if (a_message.window && GetClientRect(static_cast<HWND>(a_message.window), &client) &&
            client.right > client.left && client.bottom > client.top)
        {
            const auto x = static_cast<float>(GET_X_LPARAM(a_message.lParam) - client.left);
            const auto y = static_cast<float>(GET_Y_LPARAM(a_message.lParam) - client.top);
            const auto rect = display_viewport(m_display, client.right - client.left, client.bottom - client.top);
            if (const auto point = game_pointer(x, y,
                                                {static_cast<float>(rect.x), static_cast<float>(rect.y),
                                                 static_cast<float>(rect.width), static_cast<float>(rect.height)}))
            {
                m_state.set_pointer((*point)[0], (*point)[1]);
            }
            else
            {
                m_state.clear_pointer();
            }
        }
        else
        {
            m_state.clear_pointer();
        }
    }

    switch (a_message.message)
    {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        // Focus 復帰時に前の Window から持ち越した Auto Repeat だけが届いても押下とみなさない
        if ((static_cast<std::uintptr_t>(a_message.lParam) & (1u << 30u)) == 0)
        {
            m_state.set_key(to_game_key(a_message.wParam, a_message.lParam), true);
        }
        break;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        m_state.set_key(to_game_key(a_message.wParam, a_message.lParam), false);
        break;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: m_state.set_button(GameMouseButton::Left, true); break;
    case WM_LBUTTONUP: m_state.set_button(GameMouseButton::Left, false); break;
    case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: m_state.set_button(GameMouseButton::Right, true); break;
    case WM_RBUTTONUP: m_state.set_button(GameMouseButton::Right, false); break;
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: m_state.set_button(GameMouseButton::Middle, true); break;
    case WM_MBUTTONUP: m_state.set_button(GameMouseButton::Middle, false); break;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
    case WM_XBUTTONUP:
        m_state.set_button(GET_XBUTTON_WPARAM(a_message.wParam) == XBUTTON1 ? GameMouseButton::X1 : GameMouseButton::X2,
                           a_message.message != WM_XBUTTONUP);
        break;
    case WM_MOUSEWHEEL:
        m_state.add_wheel(0, GET_WHEEL_DELTA_WPARAM(a_message.wParam));
        break;
    case WM_MOUSEHWHEEL:
        m_state.add_wheel(GET_WHEEL_DELTA_WPARAM(a_message.wParam), 0);
        break;
    case WM_MOUSEMOVE:
    {
        if (!m_tracksMouseLeave && a_message.window)
        {
            TRACKMOUSEEVENT tracking{sizeof(TRACKMOUSEEVENT), TME_LEAVE, static_cast<HWND>(a_message.window), 0};
            m_tracksMouseLeave = TrackMouseEvent(&tracking) != FALSE;
        }
        const Position current{GET_X_LPARAM(a_message.lParam), GET_Y_LPARAM(a_message.lParam)};
        if (m_lastMouse)
        {
            m_state.add_motion(current.x - m_lastMouse->x, current.y - m_lastMouse->y);
        }
        m_lastMouse = current;
        break;
    }
    default:
        break;
    }
}
namespace detail
{
namespace
{
constexpr USHORT k_genericDesktop = 1;
constexpr USHORT k_mouse = 2;
constexpr USHORT k_keyboard = 6;

/// @brief Process 共通の受信先を調べ、別の入力処理が登録した機器種別を上書きしない
[[nodiscard]] bool registered_devices(std::vector<RAWINPUTDEVICE> &a_devices)
{
    UINT count = 0;
    if (GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE)) == UINT(-1))
    {
        return false;
    }
    if (count == 0)
    {
        return true;
    }
    a_devices.resize(count);
    const auto actual = GetRegisteredRawInputDevices(a_devices.data(), &count, sizeof(RAWINPUTDEVICE));
    if (actual == UINT(-1))
    {
        return false;
    }
    a_devices.resize(actual);
    return true;
}

/// @brief 接続と切断に対応する通常の Mouse／Keyboard だけを選別する
[[nodiscard]] bool is_pointer_or_keyboard(const RAWINPUTDEVICE &a_device) noexcept
{
    return a_device.usUsagePage == k_genericDesktop &&
           (a_device.usUsage == k_mouse || a_device.usUsage == k_keyboard);
}
} // namespace

WindowsDeviceInput::~WindowsDeviceInput()
{
    if (!m_window)
    {
        return;
    }
    try
    {
        std::vector<RAWINPUTDEVICE> registered;
        if (registered_devices(registered))
        {
            for (auto &device : registered)
            {
                if (device.hwndTarget == m_window && is_pointer_or_keyboard(device))
                {
                    device.dwFlags = RIDEV_REMOVE;
                    device.hwndTarget = nullptr;
                    RegisterRawInputDevices(&device, 1, sizeof(device));
                }
            }
        }
    }
    catch (const std::bad_alloc &)
    {
        // 破棄時に確認できなければ他の Window への登録を変更しない
    }
}

Result<void> WindowsDeviceInput::start(void *a_window)
{
    const auto window = static_cast<HWND>(a_window);
    if (!window || GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Input.devices.window"});
    }
    std::vector<RAWINPUTDEVICE> registered;
    if (!registered_devices(registered) || std::ranges::any_of(registered, is_pointer_or_keyboard))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Input.devices.in_use"});
    }
    // RIDEV_NOLEGACY と RIDEV_INPUTSINK は使わず、通常入力と前面のみの採取を維持する
    RAWINPUTDEVICE devices[] = {{k_genericDesktop, k_mouse, RIDEV_DEVNOTIFY, window},
                                {k_genericDesktop, k_keyboard, RIDEV_DEVNOTIFY, window}};
    if (!RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE)))
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Input.devices.register", GetLastError()});
    }
    m_window = window;
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) == UINT(-1))
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Input.devices.count", GetLastError()});
    }
    if (count != 0)
    {
        std::vector<RAWINPUTDEVICELIST> list(count);
        const auto actual = GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST));
        if (actual == UINT(-1))
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "Input.devices.list", GetLastError()});
        }
        for (UINT i = 0; i < actual; ++i)
        {
            connect(list[i].hDevice, list[i].dwType);
        }
    }
    return Result<void>::success();
}

WindowsDeviceInput::Device *WindowsDeviceInput::find(void *a_device) noexcept
{
    const auto it = std::ranges::find(m_devices, a_device, &Device::handle);
    return it != m_devices.end() ? &*it : nullptr;
}

void WindowsDeviceInput::connect(void *a_device, std::uint32_t a_type)
{
    if (!a_device || (a_type != RIM_TYPEMOUSE && a_type != RIM_TYPEKEYBOARD) || find(a_device))
    {
        return;
    }
    const auto kind = a_type == RIM_TYPEMOUSE ? InputDeviceKind::Mouse : InputDeviceKind::Keyboard;
    m_devices.push_back({a_device, ++m_sequence, kind, true, {}});
    m_devices.back().state.set_captured(m_isCaptured);
}

void WindowsDeviceInput::disconnect(void *a_device) noexcept
{
    if (auto *device = find(a_device))
    {
        device->handle = nullptr;
        device->state.set_captured(false);
    }
}

void WindowsDeviceInput::set_captured(bool a_isCaptured) noexcept
{
    m_isCaptured = a_isCaptured;
    for (auto &device : m_devices)
    {
        device.state.set_captured(a_isCaptured && device.handle);
    }
}

void WindowsDeviceInput::packet(const RAWINPUT &a_input)
{
    if (!m_isCaptured || !a_input.header.hDevice)
    {
        return;
    }
    auto *device = find(a_input.header.hDevice);
    if (!device)
    {
        return;
    }
    if (device->kind == InputDeviceKind::Keyboard && a_input.header.dwType == RIM_TYPEKEYBOARD)
    {
        const auto &key = a_input.data.keyboard;
        const auto details = (static_cast<std::uint32_t>(key.MakeCode) << 16) |
                             ((key.Flags & RI_KEY_E0) ? 1u << 24 : 0u);
        device->state.set_key(to_game_key(key.VKey, details), (key.Flags & RI_KEY_BREAK) == 0);
    }
    else if (device->kind == InputDeviceKind::Mouse && a_input.header.dwType == RIM_TYPEMOUSE)
    {
        const auto &mouse = a_input.data.mouse;
        if ((mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0)
        {
            device->state.add_motion(mouse.lLastX, mouse.lLastY);
        }
        else
        {
            device->state.set_pointer(mouse.lLastX / 65535.0f, mouse.lLastY / 65535.0f);
        }
        // Raw Input は左・右・中央・X1・X2 の順で Down と Up を隣り合うビットに格納する
        for (unsigned button = 0; button < static_cast<unsigned>(GameMouseButton::Count); ++button)
        {
            const auto bit = 1u << (button * 2);
            if (mouse.usButtonFlags & bit)
            {
                device->state.set_button(static_cast<GameMouseButton>(button), true);
            }
            if (mouse.usButtonFlags & (bit << 1))
            {
                device->state.set_button(static_cast<GameMouseButton>(button), false);
            }
        }
        const auto delta = static_cast<SHORT>(mouse.usButtonData);
        device->state.add_wheel(mouse.usButtonFlags & RI_MOUSE_HWHEEL ? delta : 0,
                                mouse.usButtonFlags & RI_MOUSE_WHEEL ? delta : 0);
    }
}

void WindowsDeviceInput::handle(const WindowsMessage &a_message) noexcept
{
    if (a_message.window != m_window)
    {
        return;
    }
    try
    {
        if (a_message.message == WM_INPUT_DEVICE_CHANGE)
        {
            const auto device = reinterpret_cast<HANDLE>(a_message.lParam);
            if (a_message.wParam == GIDC_REMOVAL)
            {
                disconnect(device);
            }
            else if (a_message.wParam == GIDC_ARRIVAL)
            {
                RID_DEVICE_INFO info{};
                UINT size = info.cbSize = sizeof(info);
                if (GetRawInputDeviceInfoW(device, RIDI_DEVICEINFO, &info, &size) == UINT(-1))
                {
                    m_failed = true;
                    return;
                }
                connect(device, info.dwType);
            }
        }
        else if (a_message.message == WM_INPUT && m_isCaptured && GET_RAWINPUT_CODE_WPARAM(a_message.wParam) == RIM_INPUT)
        {
            RAWINPUT input{};
            UINT size = sizeof(input);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(a_message.lParam), RID_INPUT, &input, &size,
                                sizeof(RAWINPUTHEADER)) == UINT(-1))
            {
                m_failed = true;
                return;
            }
            packet(input);
        }
    }
    catch (const std::bad_alloc &)
    {
        m_failed = true;
    }
}

Result<std::vector<InputDeviceFrame>> WindowsDeviceInput::take_frames()
{
    using framesResult = Result<std::vector<InputDeviceFrame>>;
    if (m_failed)
    {
        m_failed = false;
        return framesResult::failure({ErrorCategory::PlatformFailure, "Input.devices.message"});
    }
    try
    {
        std::vector<InputDeviceFrame> result;
        result.reserve(m_devices.size());
        for (auto &device : m_devices)
        {
            result.push_back({device.id, device.kind, device.didConnect, device.handle != nullptr,
                              device.state.take_frame()});
            device.didConnect = false;
        }
        std::erase_if(m_devices, [](const Device &a_device) { return !a_device.handle; });
        return framesResult::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        return framesResult::failure({ErrorCategory::PlatformFailure, "Input.devices.frames"});
    }
}
} // namespace detail
} // namespace cue

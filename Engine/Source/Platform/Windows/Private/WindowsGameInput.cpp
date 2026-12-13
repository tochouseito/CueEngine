#include <Platform/Windows/WindowsGameInput.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>

#include <Platform/Windows/WindowsPlatform.h>

namespace cue
{
namespace
{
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

void WindowsGameInput::set_captured(bool a_isCaptured) noexcept
{
    m_state.set_captured(a_isCaptured);
    if (m_isCaptured != a_isCaptured)
    {
        m_lastMouse.reset();
        m_isCaptured = a_isCaptured;
    }
}

void WindowsGameInput::handle(const WindowsMessage &a_message) noexcept
{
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
            m_state.set_pointer(x / static_cast<float>(client.right - client.left),
                                y / static_cast<float>(client.bottom - client.top));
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
} // namespace cue

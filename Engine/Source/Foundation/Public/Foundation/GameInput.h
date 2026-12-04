#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace cue
{
/// @brief ゲーム側で共通に使う Key。値は Script ABI と Play 通信でそのまま使うので末尾に追加する
enum class GameKey : std::uint8_t
{
    A, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
    Digit0, Digit1, Digit2, Digit3, Digit4, Digit5, Digit6, Digit7, Digit8, Digit9,
    Space, Enter, Tab, Escape, Backspace, Left, Right, Up, Down, Insert, Delete, Home, End, PageUp, PageDown,
    LeftShift, RightShift, LeftControl, RightControl, LeftAlt, RightAlt, LeftSuper, RightSuper,
    CapsLock, NumLock, ScrollLock, PrintScreen, Pause,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12, F13, F14, F15, F16, F17, F18, F19, F20, F21, F22, F23, F24,
    Numpad0, Numpad1, Numpad2, Numpad3, Numpad4, Numpad5, Numpad6, Numpad7, Numpad8, Numpad9,
    NumpadAdd, NumpadSubtract, NumpadMultiply, NumpadDivide, NumpadDecimal, NumpadEnter,
    Semicolon, Equal, Comma, Minus, Period, Slash, Grave, LeftBracket, Backslash, RightBracket, Apostrophe,
    Count
};

/// @brief ゲーム側に公開する Mouse Button
enum class GameMouseButton : std::uint8_t { Left, Right, Middle, X1, X2, Count };

inline constexpr std::uint8_t k_inputDown = 1;
inline constexpr std::uint8_t k_inputPressed = 2;
inline constexpr std::uint8_t k_inputReleased = 4;
inline constexpr std::int32_t k_inputWheelNotch = 120;

/// @brief 一つの Simulation 更新に提供する入力の所有値
/// 同じ更新中は全 Script が同じ値を読む。移動量は Client Pixel、Wheel の一目盛は 120
struct GameInputFrame final
{
    std::array<std::uint8_t, static_cast<std::size_t>(GameKey::Count)> keys{};
    std::array<std::uint8_t, static_cast<std::size_t>(GameMouseButton::Count)> buttons{};
    std::int32_t mouseDeltaX = 0;
    std::int32_t mouseDeltaY = 0;
    std::int32_t wheelX = 0;
    std::int32_t wheelY = 0;
    bool isCaptured = false;
    // Focus が同じ Frame 内に戻っても、受信側が以前の押下・移動を破棄できるようにする
    bool didReset = false;

    /// @brief 更新の終わりに Key が押されているか返す
    [[nodiscard]] constexpr bool is_down(GameKey a_key) const noexcept { return has(keys, a_key, k_inputDown); }
    /// @brief 更新までに Key が押されたか返す。押して離した場合も true
    [[nodiscard]] constexpr bool was_pressed(GameKey a_key) const noexcept { return has(keys, a_key, k_inputPressed); }
    /// @brief 更新までに Key が離されたか返す
    [[nodiscard]] constexpr bool was_released(GameKey a_key) const noexcept { return has(keys, a_key, k_inputReleased); }
    /// @brief 更新の終わりに Button が押されているか返す
    [[nodiscard]] constexpr bool is_down(GameMouseButton a_button) const noexcept { return has(buttons, a_button, k_inputDown); }
    /// @brief 更新までに Button が押されたか返す
    [[nodiscard]] constexpr bool was_pressed(GameMouseButton a_button) const noexcept { return has(buttons, a_button, k_inputPressed); }
    /// @brief 更新までに Button が離されたか返す
    [[nodiscard]] constexpr bool was_released(GameMouseButton a_button) const noexcept { return has(buttons, a_button, k_inputReleased); }

  private:
    /// @brief 無効な列挙値で配列を参照しない
    template <typename T, std::size_t Size>
    [[nodiscard]] static constexpr bool has(const std::array<std::uint8_t, Size> &a_values, T a_code,
                                             std::uint8_t a_flag) noexcept
    {
        const auto index = static_cast<std::size_t>(a_code);
        return index < Size && (a_values[index] & a_flag) != 0;
    }
};

/// @brief Owner Thread 上で OS イベントまたは Play からの入力を次回更新まで蓄積する
class GameInputState final
{
  public:
    /// @brief Focus / Capture の切替で古い押下・差分を破棄し、未消費の操作を別の入力先へ持ち越さない
    constexpr void set_captured(bool a_isCaptured) noexcept
    {
        if (m_pending.isCaptured != a_isCaptured)
        {
            m_pending = {};
            m_pending.isCaptured = a_isCaptured;
            m_pending.didReset = true;
        }
    }

    /// @brief Key の状態変化を記録する。繰り返し通知は押下回数に加えない
    constexpr void set_key(GameKey a_key, bool a_isDown) noexcept { set(m_pending.keys, a_key, a_isDown); }
    /// @brief Button の状態変化を記録する
    constexpr void set_button(GameMouseButton a_button, bool a_isDown) noexcept { set(m_pending.buttons, a_button, a_isDown); }

    /// @brief 次の Simulation 更新まで Mouse の移動量を加算する
    constexpr void add_motion(std::int32_t a_x, std::int32_t a_y) noexcept
    {
        if (m_pending.isCaptured)
        {
            accumulate(m_pending.mouseDeltaX, a_x);
            accumulate(m_pending.mouseDeltaY, a_y);
        }
    }

    /// @brief 次の Simulation 更新まで垂直・水平 Wheel を加算する
    constexpr void add_wheel(std::int32_t a_x, std::int32_t a_y) noexcept
    {
        if (m_pending.isCaptured)
        {
            accumulate(m_pending.wheelX, a_x);
            accumulate(m_pending.wheelY, a_y);
        }
    }

    /// @brief 送信順に所有値を取り込む。Focus の切替を越えて一時入力を合成しない
    constexpr void merge(const GameInputFrame &a_frame) noexcept
    {
        if (a_frame.didReset)
        {
            m_pending = {};
            m_pending.didReset = true;
        }
        set_captured(a_frame.isCaptured);
        if (a_frame.isCaptured)
        {
            merge_states(m_pending.keys, a_frame.keys);
            merge_states(m_pending.buttons, a_frame.buttons);
            add_motion(a_frame.mouseDeltaX, a_frame.mouseDeltaY);
            add_wheel(a_frame.wheelX, a_frame.wheelY);
        }
    }

    /// @brief 更新境界で値を返す。保持中の Key / Button は次の更新にも引継ぎ、一時値は一度だけ返す
    [[nodiscard]] constexpr GameInputFrame take_frame() noexcept
    {
        const auto frame = m_pending;
        for (auto &key : m_pending.keys)
        {
            key &= k_inputDown;
        }
        for (auto &button : m_pending.buttons)
        {
            button &= k_inputDown;
        }
        m_pending.mouseDeltaX = m_pending.mouseDeltaY = m_pending.wheelX = m_pending.wheelY = 0;
        m_pending.didReset = false;
        return frame;
    }

  private:
    /// @brief 有効な Capture 中だけ状態と押下・解放の両方の記録を保つ
    template <typename T, std::size_t Size>
    constexpr void set(std::array<std::uint8_t, Size> &a_values, T a_code, bool a_isDown) noexcept
    {
        const auto index = static_cast<std::size_t>(a_code);
        if (!m_pending.isCaptured || index >= Size)
        {
            return;
        }
        auto &flags = a_values[index];
        const bool wasDown = (flags & k_inputDown) != 0;
        if (wasDown != a_isDown)
        {
            flags = a_isDown ? static_cast<std::uint8_t>(flags | k_inputDown | k_inputPressed)
                            : static_cast<std::uint8_t>((flags & ~k_inputDown) | k_inputReleased);
        }
    }

    /// @brief 受信間に複数の画面 Frame があっても、すべての押下と解放を次の更新まで維持する
    template <std::size_t Size>
    static constexpr void merge_states(std::array<std::uint8_t, Size> &a_saved,
                                        const std::array<std::uint8_t, Size> &a_new) noexcept
    {
        for (std::size_t index = 0; index < Size; ++index)
        {
            a_saved[index] = static_cast<std::uint8_t>((a_saved[index] & (k_inputPressed | k_inputReleased)) | a_new[index]);
        }
    }

    /// @brief 長く更新されない場合も符号付き整数を Overflow させない
    static constexpr void accumulate(std::int32_t &a_total, std::int32_t a_add) noexcept
    {
        constexpr auto k_min = (std::numeric_limits<std::int32_t>::min)();
        constexpr auto k_max = (std::numeric_limits<std::int32_t>::max)();
        const auto sum = static_cast<std::int64_t>(a_total) + a_add;
        a_total = sum < k_min ? k_min : sum > k_max ? k_max : static_cast<std::int32_t>(sum);
    }

    GameInputFrame m_pending;
};
} // namespace cue

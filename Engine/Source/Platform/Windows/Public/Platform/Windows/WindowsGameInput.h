#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

#include <Foundation/GameInput.h>

namespace cue
{
struct WindowsMessage;

/// @brief Window Owner Thread の Native Message をゲーム用の所有値へ変換する
/// 呼出側が Window / View の Focus を判断する。ゲーム入力を採取しても OS や Editor の処理は継続する
class WindowsGameInput final
{
  public:
    /// @brief ゲームが Focus を取得・喪失したときに古い入力量を隔離する
    void set_captured(bool a_isCaptured) noexcept;
    /// @brief Owner Thread で既存の WndProc から同期配送された Message を採取する
    void handle(const WindowsMessage &a_message) noexcept;
    /// @brief 次の Simulation または Editor Play 送信境界で一時入力を受け取る
    [[nodiscard]] GameInputFrame take_frame() noexcept;

  private:
    struct Position final
    {
        std::int32_t x;
        std::int32_t y;
    };

    GameInputState m_state;
    std::optional<Position> m_lastMouse;
    std::array<std::chrono::steady_clock::time_point, k_gamepadCount> m_nextGamepadPoll{};
    bool m_isCaptured = false;
    bool m_tracksMouseLeave = false;
};
} // namespace cue

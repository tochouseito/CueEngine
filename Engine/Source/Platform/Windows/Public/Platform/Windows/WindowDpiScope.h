#pragma once

#include <windows.h>

namespace cue
{
/// @brief HWND の生成や移動を Monitor 別 DPI で行い、呼出側の Thread 設定を復元する
class WindowDpiScope final
{
  public:
    /// @brief 作成した Window Procedure はこの DPI Context で実行される
    WindowDpiScope() noexcept : m_original(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
    WindowDpiScope(const WindowDpiScope &) = delete;
    WindowDpiScope &operator=(const WindowDpiScope &) = delete;
    /// @brief 生成が失敗した場合も元の Context に戻す
    ~WindowDpiScope()
    {
        if (m_original)
        {
            SetThreadDpiAwarenessContext(m_original);
        }
    }
    /// @brief Context 変更が成功したか返す
    [[nodiscard]] bool is_active() const noexcept { return m_original != nullptr; }

  private:
    DPI_AWARENESS_CONTEXT m_original;
};

} // namespace cue

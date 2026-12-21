#pragma once

#include <cstdint>
#include <string>

namespace cue
{
/// @brief Windowの描画領域をPixel単位で表す
struct WindowSize final
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

/// @brief HostがWindowの継続と表示状態を判断するためのEvent種別
enum class WindowEventType
{
    CloseRequested,
    Resized,
    Minimized,
    Restored,
    FocusGained,
    FocusLost,
    DpiChanged,
    DisplayChanged,
    Destroyed,
    DevicesChanged,
};

/// @brief Window が属する Monitor の現在の表示設定を所有する
struct WindowDisplayInfo final
{
    // Win32 の Monitor device name。移動先の識別に使い、保存用の永続 ID とみなさない
    std::string monitorName;
    WindowSize resolution;
    std::uint32_t dpi = 0;
    // EnumDisplaySettingsExW の公称値。0 は Refresh を取得できないことを表す
    std::uint32_t refreshHz = 0;
};

/// @brief Window ProcedureからHostへ渡す所有値のEvent
struct WindowEvent final
{
    // Close・寸法変更・最小化・破棄の通知を識別する
    WindowEventType type = WindowEventType::Destroyed;
    // Event が通知した時点の Client 領域の寸法
    WindowSize clientSize;
    // DPI 変更通知以外は 0。最新値は Window::display_info() から取得する
    std::uint32_t dpi = 0;
};
} // namespace cue

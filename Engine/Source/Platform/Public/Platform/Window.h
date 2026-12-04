#pragma once

#include <Foundation/Result.h>
#include <Platform/InputEventTiming.h>
#include <Platform/WindowEvent.h>

#include <string>
#include <vector>

namespace cue
{
/// @brief 作成時のTitleとClient Areaの要求Sizeを所有する
struct WindowDescriptor final
{
    // OS の Window に表示する UTF-8 の Title
    std::string title;
    // 装飾枠を含めない描画領域の初期寸法
    WindowSize clientSize;
};

/// @brief Windowの生成から破棄までをHostへ公開する状態
enum class WindowState
{
    Created,
    Visible,
    CloseRequested,
    Destroyed,
};

/// @brief 一つのWindowとそのEvent Queueを一意に所有する公開契約
///
/// 呼出側がWindowを所有し、WindowSystemより先に破棄する
/// 全操作と破棄は生成Threadで行い、再入しない。失敗時は各操作前の状態を維持する
class Window
{
public:
    /// @brief Native Windowを所有契約に従って解放する
    virtual ~Window() = default;

    /// @brief Windowを表示し、失敗時は表示前の状態を維持する
    [[nodiscard]] virtual Result<void> show() = 0;

    /// @brief Windowを明示的に破棄する。二度目以降は成功とする
    [[nodiscard]] virtual Result<void> destroy() = 0;

    /// @brief 保留中の Close 要求を取り消し、要求前の生存状態へ戻す
    /// Owner Thread 専用。Host が Close Event を消費した後に呼ぶ。生存状態なら何もしない
    /// 非対応実装と破棄済み Window は失敗し、状態を変更しない
    [[nodiscard]] virtual Result<void> cancel_close_request()
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Window.cancel_close_request.unsupported"});
    }

    /// @brief 現在のLifecycle状態を返す
    [[nodiscard]] virtual WindowState state() const noexcept = 0;

    /// @brief Client AreaのSizeを返す
    [[nodiscard]] virtual WindowSize client_size() const noexcept = 0;

    /// @brief Window が入力 Focus を保持するか返す
    /// Owner Thread 専用。破棄後または非対応の Window は false を返す
    [[nodiscard]] virtual bool is_focused() const noexcept
    {
        return false;
    }

    /// @brief 現在属する Monitor の DPI・解像度・公称 Refresh を所有値で返す
    /// Owner Thread 専用。失敗時は Window 状態を変えない。非対応実装は InvalidState を返す
    [[nodiscard]] virtual Result<WindowDisplayInfo> display_info() const
    {
        return Result<WindowDisplayInfo>::failure({ErrorCategory::InvalidState, "Window.display_info.unsupported"});
    }

    /// @brief FIFOの次のEventを取り出し、空なら出力値を変更しない
    [[nodiscard]] virtual bool try_pop_event(WindowEvent& a_event) noexcept = 0;

    /// @brief Frame が採用する入力観測値を移し、出力側の空き容量を次の観測へ再利用する
    /// Owner Thread 専用。入力のない実装は空を返す。出力の旧標本は消費済みであること
    virtual void take_input_events(std::vector<InputEventTiming> &a_events) noexcept
    {
        a_events.clear();
    }
};
} // namespace cue

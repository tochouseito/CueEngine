#include <Platform/Windows/WindowsPlatform.h>

#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <Foundation/Windows/UtfConversion.h>

namespace cue
{
namespace
{
class WindowsWindow;

/// @brief HWND の生成だけを Monitor 別 DPI で行い、呼出側の Thread 設定を復元する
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

/// @brief Win32の呼出ThreadとWindow Classを管理する
class WindowsWindowSystem final : public WindowSystem
{
public:
    /// @brief 呼出Threadと固有Window Class名を記録する
    explicit WindowsWindowSystem(Clock &a_clock);

    /// @brief Window破棄後にWindow Classを解除する
    ~WindowsWindowSystem() override;

    /// @brief 入力の時計を System と Window の生存中だけ借用する
    [[nodiscard]] Clock &clock() const noexcept
    {
        return m_clock;
    }

    /// @brief 単一Main Windowを検証・生成する
    [[nodiscard]] Result<std::unique_ptr<Window>> create_window(const WindowDescriptor& a_descriptor) override;

    /// @brief Thread Queueを待機なしで処理する
    [[nodiscard]] Result<PumpStatus> pump_events() override;

    /// @brief Window ProcedureのEvent追加失敗を記録する
    void report_event_failure() noexcept;

    /// @brief 外部 Handler の例外を次の Pump へ伝える
    void report_handler_failure() noexcept;

    /// @brief Window破棄後に非所有参照を解除する
    void release_window(WindowsWindow* a_window) noexcept;

    /// @brief 公開済みMain Windowの終了要求を即時記録する
    void mark_quit_requested() noexcept;

private:
    /// @brief Window Classを必要なら登録する
    [[nodiscard]] Result<void> register_class();

    Clock &m_clock;
    DWORD m_threadId;
    HINSTANCE m_instance;
    std::wstring m_className;
    WindowsWindow* m_active = nullptr;
    bool m_isClassRegistered = false;
    bool m_hasEventFailure = false;
    bool m_hasHandlerFailure = false;
    bool m_isQuitRequested = false;
};

/// @brief HWNDとEvent Queueを所有する
class WindowsWindow final : public Window
{
public:
    /// @brief 生成前のWindow Ownerを作る
    WindowsWindow(WindowsWindowSystem& a_system, DWORD a_threadId) noexcept
        : m_system(a_system), m_threadId(a_threadId)
    {
    }

    /// @brief Native Windowが残る場合は生成Thread上で解放する
    ~WindowsWindow() override
    {
        // HWND が残る場合は生成 Thread で破棄し、破棄失敗を見過ごさない
        if (m_handle)
        {
            if (m_threadId != GetCurrentThreadId() || !destroy().has_value())
            {
                std::terminate();
            }
        }
    }

    /// @brief Native生成成功後のHandleをRollback可能なOwnerへ関連付ける
    void attach(HWND a_handle) noexcept
    {
        m_handle = a_handle;
    }

    /// @brief Client Sizeを確定してMain Windowを公開状態へ移す
    void publish(WindowSize a_clientSize) noexcept
    {
        m_clientSize = a_clientSize;
        m_isFocused = GetFocus() == m_handle;
        m_monitor = MonitorFromWindow(m_handle, MONITOR_DEFAULTTONEAREST);
        m_isPublished = true;
    }

    /// @brief Swap Chain作成中にWindowより短い期間だけHWNDを借用させる
    [[nodiscard]] HWND native_handle() const noexcept
    {
        return m_handle;
    }

    /// @brief Native Handle借用をWindow生成Threadに限定する
    [[nodiscard]] bool is_owner_thread() const noexcept
    {
        return GetCurrentThreadId() == m_threadId;
    }

    /// @brief Handler の所有権を受け取り、古い Token と区別する世代を発行する
    [[nodiscard]] Result<WindowsMessageHandlerToken> register_handler(windowsMessageHandler a_handler)
    {
        using HandlerResult = Result<WindowsMessageHandlerToken>;
        if (!is_owner_thread())
        {
            return HandlerResult::failure({ErrorCategory::WrongThread, "Window.register_handler"});
        }
        if (!a_handler || !m_handle)
        {
            return HandlerResult::failure({ErrorCategory::InvalidArgument, "Window.register_handler"});
        }
        if (m_handler || m_handlerDepth != 0 || m_handlerGeneration == (std::numeric_limits<std::uint64_t>::max)())
        {
            return HandlerResult::failure({ErrorCategory::InvalidState, "Window.register_handler"});
        }
        m_handler = std::move(a_handler);
        ++m_handlerGeneration;
        return HandlerResult::success({this, m_handlerGeneration});
    }

    /// @brief 登録元の Token だけが Handler を解除できるよう検証する
    [[nodiscard]] Result<void> unregister_handler(WindowsMessageHandlerToken a_token)
    {
        if (!is_owner_thread())
        {
            return Result<void>::failure({ErrorCategory::WrongThread, "Window.unregister_handler"});
        }
        if (a_token.window != this || a_token.generation == 0 || a_token.generation != m_handlerGeneration)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Window.unregister_handler"});
        }
        if (m_handlerDepth != 0)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Window.unregister_handler"});
        }
        m_handler = {};
        return Result<void>::success();
    }

    /// @brief Windowを表示する
    [[nodiscard]] Result<void> show() override
    {
        // Win32 操作と状態変更は生成 Thread だけで行う
        if (GetCurrentThreadId() != m_threadId)
        {
            return Result<void>::failure({ErrorCategory::WrongThread, "Window.show"});
        }
        if (!m_handle || m_state == WindowState::CloseRequested || m_state == WindowState::Destroyed)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Window.show"});
        }

        // ShowWindow の呼出後に公開状態を更新する
        ShowWindow(m_handle, SW_SHOW);
        m_state = WindowState::Visible;
        return Result<void>::success();
    }

    /// @brief HWNDを明示的に破棄する
    [[nodiscard]] Result<void> destroy() override
    {
        // HWND を所有する Thread 以外からの破棄を拒否する
        if (GetCurrentThreadId() != m_threadId)
        {
            return Result<void>::failure({ErrorCategory::WrongThread, "Window.destroy"});
        }
        if (!m_handle)
        {
            return Result<void>::success();
        }
        if (m_handlerDepth != 0)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Window.destroy.handler"});
        }
        // WM_DESTROY と WM_NCDESTROY は DestroyWindow の呼出中に同期して届く
        if (!DestroyWindow(m_handle))
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "DestroyWindow", GetLastError()});
        }

        // System 側に残る非所有参照も解除する
        m_system.release_window(this);
        return Result<void>::success();
    }

    /// @brief Host が拒否した Close 要求を要求前の状態へ戻す
    [[nodiscard]] Result<void> cancel_close_request() override
    {
        // Event の消費と状態復帰を Window の生成 Thread に限定する
        if (GetCurrentThreadId() != m_threadId)
        {
            return Result<void>::failure({ErrorCategory::WrongThread, "Window.cancel_close_request"});
        }
        if (!m_handle || m_state == WindowState::Destroyed || m_handlerDepth != 0)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Window.cancel_close_request"});
        }
        // 表示前の Window も正しく復元し、以後の Close 要求を再び通知可能にする
        if (m_state == WindowState::CloseRequested)
        {
            m_state = m_stateBeforeClose;
        }
        return Result<void>::success();
    }

    /// @brief 現在のWindow状態を返す
    [[nodiscard]] WindowState state() const noexcept override
    {
        return m_state;
    }

    /// @brief 最後の非最小化Client Sizeを返す
    [[nodiscard]] WindowSize client_size() const noexcept override
    {
        return m_clientSize;
    }

    /// @brief 入力 Focus の現在状態を Window Owner へ返す
    [[nodiscard]] bool is_focused() const noexcept override
    {
        return m_handle && m_isFocused;
    }

    /// @brief 現在の Monitor から DPI、物理解像度と公称 Refresh を問い合わせる
    [[nodiscard]] Result<WindowDisplayInfo> display_info() const override
    {
        using DisplayResult = Result<WindowDisplayInfo>;
        if (!is_owner_thread())
        {
            return DisplayResult::failure({ErrorCategory::WrongThread, "Window.display_info"});
        }
        if (!m_handle)
        {
            return DisplayResult::failure({ErrorCategory::InvalidState, "Window.display_info"});
        }
        const HMONITOR monitor = MonitorFromWindow(m_handle, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW monitorInfo{};
        monitorInfo.cbSize = sizeof(monitorInfo);
        if (!monitor || !GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO *>(&monitorInfo)))
        {
            return DisplayResult::failure({ErrorCategory::PlatformFailure, "GetMonitorInfoW", GetLastError()});
        }
        const UINT dpi = GetDpiForWindow(m_handle);
        if (dpi == 0)
        {
            return DisplayResult::failure({ErrorCategory::PlatformFailure, "GetDpiForWindow", GetLastError()});
        }
        try
        {
            auto name = utf16_to_utf8(monitorInfo.szDevice);
            if (!name.has_value())
            {
                return DisplayResult::failure(*name.try_error());
            }
            WindowDisplayInfo info;
            info.monitorName = name.take_value();
            info.dpi = dpi;
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (EnumDisplaySettingsExW(monitorInfo.szDevice, ENUM_CURRENT_SETTINGS, &mode, 0))
            {
                info.resolution = {mode.dmPelsWidth, mode.dmPelsHeight};
                if ((mode.dmFields & DM_DISPLAYFREQUENCY) && mode.dmDisplayFrequency > 1)
                {
                    info.refreshHz = mode.dmDisplayFrequency;
                }
            }
            else
            {
                // Display mode が一時的に取得できなくても Monitor の表示矩形を公開する
                info.resolution = {
                    static_cast<std::uint32_t>(monitorInfo.rcMonitor.right - monitorInfo.rcMonitor.left),
                    static_cast<std::uint32_t>(monitorInfo.rcMonitor.bottom - monitorInfo.rcMonitor.top)};
            }
            return DisplayResult::success(std::move(info));
        }
        catch (const std::bad_alloc &)
        {
            return DisplayResult::failure({ErrorCategory::PlatformFailure, "Window.display_info.allocation"});
        }
    }

    /// @brief Event Queueから一件を取得する
    [[nodiscard]] bool try_pop_event(WindowEvent& a_event) noexcept override
    {
        // Event がなければ出力引数を変更しない
        if (m_events.empty())
        {
            return false;
        }
        a_event = m_events.front();
        m_events.pop_front();
        return true;
    }

    /// @brief UI 構築前に入力の全観測値を Frame へ移し、Window 側を次の入力受付へ戻す
    void take_input_events(std::vector<InputEventTiming> &a_events) noexcept override
    {
        // 到達済み入力の所有配列を渡し、Window 側の保留一覧を空にする
        a_events.clear();
        a_events.swap(m_inputEvents);
    }

    /// @brief Window MessageをEventとLifecycle状態へ変換する
    static LRESULT CALLBACK window_proc(HWND a_handle, UINT a_message, WPARAM a_wParam, LPARAM a_lParam) noexcept
    {
        // 生成途中から届く Message を Window Owner へ関連付ける
        if (a_message == WM_NCCREATE)
        {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(a_lParam);
            auto* window = static_cast<WindowsWindow*>(create->lpCreateParams);
            SetLastError(0);
            // Native Window と利用側の状態を関連付ける
            if (SetWindowLongPtrW(a_handle, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(window)) == 0 &&
                GetLastError() != 0)
            {
                return FALSE;
            }
        }

        // 関連付け前または解除後の Message は Win32 標準処理へ委ねる
        auto* window = reinterpret_cast<WindowsWindow*>(GetWindowLongPtrW(a_handle, GWLP_USERDATA));
        if (!window)
        {
            return DefWindowProcW(a_handle, a_message, a_wParam, a_lParam);
        }

        // UI Handler より前に時刻を採る。OS が統合した移動や物理 Device の遅延は含まない
        InputEventTiming inputTiming;
        if ((a_message >= WM_KEYFIRST && a_message <= WM_KEYLAST) ||
            (a_message >= WM_MOUSEFIRST && a_message <= WM_MOUSELAST))
        {
            try
            {
                if (window->m_inputSequence == (std::numeric_limits<std::uint64_t>::max)())
                {
                    window->m_system.report_event_failure();
                }
                else
                {
                    inputTiming = {++window->m_inputSequence, window->m_system.clock().now()};
                    window->m_inputEvents.push_back(inputTiming);
                }
            }
            catch (...)
            {
                // 計測標本の欠落を成功として続けず、Pump の失敗で公開する
                window->m_system.report_event_failure();
            }
        }
        // UI に入力を観測させるが、必須の Lifecycle 処理を消費させない
        // SetCapture 等による再入中も Handler の差し替えと解除を拒否する
        WindowsMessageResult handled;
        if (window->m_handler)
        {
            ++window->m_handlerDepth;
            try
            {
                handled = window->m_handler({a_handle, a_message, a_wParam, a_lParam, inputTiming});
            }
            catch (...)
            {
                window->m_system.report_handler_failure();
            }
            --window->m_handlerDepth;
        }

        switch (a_message)
        {
        case WM_SETFOCUS:
            if (!window->m_isFocused)
            {
                window->m_isFocused = true;
                window->queue_event({WindowEventType::FocusGained, window->m_clientSize});
            }
            return handled.isHandled ? static_cast<LRESULT>(handled.result)
                                     : DefWindowProcW(a_handle, a_message, a_wParam, a_lParam);

        case WM_KILLFOCUS:
            if (window->m_isFocused)
            {
                window->m_isFocused = false;
                window->queue_event({WindowEventType::FocusLost, window->m_clientSize});
            }
            return handled.isHandled ? static_cast<LRESULT>(handled.result)
                                     : DefWindowProcW(a_handle, a_message, a_wParam, a_lParam);

        case WM_DPICHANGED:
        {
            // 推奨矩形を適用すると Client Size と Monitor 移動が通常の通知として続く
            const auto *suggested = reinterpret_cast<const RECT *>(a_lParam);
            if (suggested)
            {
                if (!SetWindowPos(a_handle, nullptr, suggested->left, suggested->top,
                                  suggested->right - suggested->left, suggested->bottom - suggested->top,
                                  SWP_NOZORDER | SWP_NOACTIVATE))
                {
                    window->m_system.report_event_failure();
                }
            }
            window->queue_event({WindowEventType::DpiChanged, window->m_clientSize,
                                 static_cast<std::uint32_t>(HIWORD(a_wParam))});
            return 0;
        }

        case WM_DISPLAYCHANGE:
            window->queue_event({WindowEventType::DisplayChanged, window->m_clientSize});
            return 0;

        case WM_MOVE:
        {
            const HMONITOR monitor = MonitorFromWindow(a_handle, MONITOR_DEFAULTTONEAREST);
            if (window->m_isPublished && monitor && monitor != window->m_monitor)
            {
                window->m_monitor = monitor;
                window->queue_event({WindowEventType::DisplayChanged, window->m_clientSize});
            }
            return handled.isHandled ? static_cast<LRESULT>(handled.result)
                                     : DefWindowProcW(a_handle, a_message, a_wParam, a_lParam);
        }

        case WM_CLOSE:
            // Close 要求を通知し、破棄するかどうかは Host に任せる
            if (window->m_state != WindowState::CloseRequested && window->m_state != WindowState::Destroyed)
            {
                window->m_stateBeforeClose = window->m_state;
                window->m_state = WindowState::CloseRequested;
                window->queue_event({WindowEventType::CloseRequested, {}});
            }
            return 0;

        case WM_SIZE:
            // 最小化中は直前の有効な Client Size を保持する
            if (a_wParam == SIZE_MINIMIZED)
            {
                if (!window->m_isMinimized)
                {
                    window->m_isMinimized = true;
                    window->queue_event({WindowEventType::Minimized, {}});
                }
            }
            else
            {
                // Client Sizeが0でも通知し、Renderer側の描画を復帰まで保留する
                RECT clientRect{};
                if (GetClientRect(a_handle, &clientRect))
                {
                    // WM_SIZE の外形値ではなく現在の Client 領域を採用する
                    const auto width = static_cast<std::uint32_t>(clientRect.right - clientRect.left);
                    const auto height = static_cast<std::uint32_t>(clientRect.bottom - clientRect.top);
                    window->m_clientSize = {width, height};
                    // 最小化からの復帰と通常 Resize を Event の種類で区別する
                    const auto type = window->m_isMinimized ? WindowEventType::Restored : WindowEventType::Resized;
                    window->m_isMinimized = false;
                    window->queue_event({type, window->m_clientSize});
                }
            }
            return 0;

        case WM_DESTROY:
            // 公開前の Rollback では Application 全体の終了を通知しない
            window->m_state = WindowState::Destroyed;
            window->queue_event({WindowEventType::Destroyed, {}});
            if (window->m_isPublished)
            {
                window->m_system.mark_quit_requested();
                PostQuitMessage(0);
            }
            return 0;

        case WM_NCDESTROY:
            // HWND が無効になる前に Callback 用 Pointer と借用を解除する
            SetWindowLongPtrW(a_handle, GWLP_USERDATA, 0);
            window->m_handle = nullptr;
            window->m_handler = {};
            window->m_system.release_window(window);
            return DefWindowProcW(a_handle, a_message, a_wParam, a_lParam);

        default:
            return handled.isHandled ? static_cast<LRESULT>(handled.result)
                                     : DefWindowProcW(a_handle, a_message, a_wParam, a_lParam);
        }
    }

private:
    /// @brief Win32 Callback内のAllocation失敗をPump側へ渡す
    void queue_event(WindowEvent a_event) noexcept
    {
        // Window Procedure 内の Event 確保失敗を次の Pump へ伝える
        // Win32 Callback から例外を出さず、後続の Pump で失敗を返す
        try
        {
            m_events.push_back(a_event);
        }
        catch (...)
        {
            m_system.report_event_failure();
        }
    }

    WindowsWindowSystem& m_system;
    DWORD m_threadId;
    HWND m_handle = nullptr;
    WindowSize m_clientSize{};
    WindowState m_state = WindowState::Created;
    WindowState m_stateBeforeClose = WindowState::Created;
    std::deque<WindowEvent> m_events;
    std::vector<InputEventTiming> m_inputEvents;
    std::uint64_t m_inputSequence = 0;
    windowsMessageHandler m_handler;
    std::uint64_t m_handlerGeneration = 0;
    std::uint32_t m_handlerDepth = 0;
    bool m_isMinimized = false;
    bool m_isFocused = false;
    bool m_isPublished = false;
    HMONITOR m_monitor = nullptr;
};

/// @brief Thread固有のWindow Class名を作る
WindowsWindowSystem::WindowsWindowSystem(Clock &a_clock)
    : m_clock(a_clock), m_threadId(GetCurrentThreadId()),
      m_instance(GetModuleHandleW(nullptr)),
      m_className(L"CueEngineWindow_" + std::to_wstring(reinterpret_cast<std::uintptr_t>(this)))
{
}

/// @brief 生成済みWindowがないことを確認してClassを解除する
WindowsWindowSystem::~WindowsWindowSystem()
{
    // Window より先に System が破棄されると非所有参照が失効する
    if (m_threadId != GetCurrentThreadId() || m_active)
    {
        std::terminate();
    }
    if (m_isClassRegistered)
    {
        UnregisterClassW(m_className.c_str(), m_instance);
    }
}

/// @brief Window Classを初回だけ登録する
Result<void> WindowsWindowSystem::register_class()
{
    // 同じ System での再試行では登録済み Class を再利用する
    if (m_isClassRegistered)
    {
        return Result<void>::success();
    }

    // Window Procedure と Class 名を Win32 へ登録する
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &WindowsWindow::window_proc;
    windowClass.hInstance = m_instance;
    windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    windowClass.lpszClassName = m_className.c_str();
    // Window Procedure と Class 名を OS へ登録する
    if (!RegisterClassExW(&windowClass))
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "RegisterClassExW", GetLastError()});
    }

    m_isClassRegistered = true;
    return Result<void>::success();
}

/// @brief Descriptorを検証してWin32 Windowを生成する
Result<std::unique_ptr<Window>> WindowsWindowSystem::create_window(const WindowDescriptor& a_descriptor)
{
    using WindowResult = Result<std::unique_ptr<Window>>;

    // 呼び出し Thread が正しいか、既に Window があるか、終了要求が出ていないかを確認する
    if (GetCurrentThreadId() != m_threadId)
    {
        return WindowResult::failure({ErrorCategory::WrongThread, "WindowSystem.create_window"});
    }
    if (m_active || m_isQuitRequested)
    {
        return WindowResult::failure({ErrorCategory::InvalidState, "WindowSystem.create_window"});
    }
    // Descriptorの妥当性を確認する
    // タイトルが空、NUL文字、クライアントサイズが0、int型の最大値を超える場合は失敗とする
    if (a_descriptor.title.empty() || a_descriptor.title.find('\0') != std::string::npos ||
        a_descriptor.clientSize.width == 0 || a_descriptor.clientSize.height == 0 ||
        a_descriptor.clientSize.width > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        a_descriptor.clientSize.height > static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
    {
        return WindowResult::failure({ErrorCategory::InvalidArgument, "WindowDescriptor"});
    }

    // タイトルをUTF-16に変換する
    // Window Title を Win32 が要求する UTF-16 へ変換する
    auto titleResult = utf8_to_utf16(a_descriptor.title);
    if (!titleResult.has_value())
    {
        return WindowResult::failure(std::move(*titleResult.try_error()));
    }
    std::wstring title = titleResult.take_value();

    WindowDpiScope dpiScope;
    if (!dpiScope.is_active())
    {
        return WindowResult::failure({ErrorCategory::PlatformFailure, "SetThreadDpiAwarenessContext", GetLastError()});
    }

    // クライアントサイズからウィンドウの外枠サイズを計算する
    RECT outerRect{0, 0, static_cast<LONG>(a_descriptor.clientSize.width),
                   static_cast<LONG>(a_descriptor.clientSize.height)};
    constexpr DWORD k_windowStyle = WS_OVERLAPPEDWINDOW;
    // 起動時は既定 Monitor の DPI で枠を算出し、以後の移動は WM_DPICHANGED の推奨矩形を採用する
    const UINT initialDpi = GetDpiForSystem();
    if (initialDpi == 0 || !AdjustWindowRectExForDpi(&outerRect, k_windowStyle, FALSE, 0, initialDpi))
    {
        return WindowResult::failure({ErrorCategory::PlatformFailure, "AdjustWindowRectExForDpi", GetLastError()});
    }
    // 装飾枠を含む寸法が Native の座標範囲へ収まるか確認する
    const auto outerWidth = static_cast<std::int64_t>(outerRect.right) - outerRect.left;
    const auto outerHeight = static_cast<std::int64_t>(outerRect.bottom) - outerRect.top;
    if (outerWidth <= 0 || outerHeight <= 0 || outerWidth > std::numeric_limits<int>::max() ||
        outerHeight > std::numeric_limits<int>::max())
    {
        return WindowResult::failure({ErrorCategory::InvalidArgument, "WindowDescriptor.clientSize"});
    }

    // Window Classを登録する
    auto registered = register_class();
    if (!registered.has_value())
    {
        return WindowResult::failure(std::move(*registered.try_error()));
    }

    // ウィンドウを作成する
    // Native Window の生成前に C++ 側の所有者を確保する
    auto window = std::make_unique<WindowsWindow>(*this, m_threadId);
    const auto handle = CreateWindowExW(0, m_className.c_str(), title.c_str(), k_windowStyle,
                                       CW_USEDEFAULT, CW_USEDEFAULT, static_cast<int>(outerWidth),
                                       static_cast<int>(outerHeight), nullptr, nullptr, m_instance, window.get());
    if (!handle)
    {
        return WindowResult::failure({ErrorCategory::PlatformFailure, "CreateWindowExW", GetLastError()});
    }

    // 作成した HWND を WindowsWindow の破棄対象として関連付ける
    window->attach(handle);

    // クライアントサイズを取得する
    RECT clientRect{};
    if (!GetClientRect(handle, &clientRect))
    {
        // Size を確定できなければ公開前の Window を破棄する
        const auto nativeCode = GetLastError();
        // 生成後の公開に失敗した Window も同じ所有先から破棄する
        auto rollback = window->destroy();
        if (!rollback.has_value())
        {
            return WindowResult::failure(std::move(*rollback.try_error()));
        }
        return WindowResult::failure({ErrorCategory::PlatformFailure, "GetClientRect", nativeCode});
    }

    // 実際の Client Size を Window の状態に保存する
    window->publish({static_cast<std::uint32_t>(clientRect.right - clientRect.left),
                     static_cast<std::uint32_t>(clientRect.bottom - clientRect.top)});

    // Window の一意所有権は呼出側へ渡し、System は非所有 Pointer だけ保持する
    m_active = window.get();
    return WindowResult::success(std::move(window));
}

/// @brief Message Queueを最後まで処理し、終了要求を保持する
Result<PumpStatus> WindowsWindowSystem::pump_events()
{
    // Message Queue は生成 Thread に属する
    if (GetCurrentThreadId() != m_threadId)
    {
        return Result<PumpStatus>::failure({ErrorCategory::WrongThread, "WindowSystem.pump_events"});
    }

    // WM_QUIT は Dispatch せず終了状態として保持する
    MSG message{};
    // Quit を含む保留 Message を処理し、Callback の失敗を Result へ集約する
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
    {
        if (message.message == WM_QUIT)
        {
            m_isQuitRequested = true;
            continue;
        }
        TranslateMessage(&message);
        // 取得済み Message を対象 Window の Procedure へ配送する
        DispatchMessageW(&message);
    }

    // Callback 内で Event を保持できなかった場合は成功を返さない
    if (m_hasEventFailure)
    {
        return Result<PumpStatus>::failure({ErrorCategory::PlatformFailure, "WindowEventQueue"});
    }
    if (m_hasHandlerFailure)
    {
        return Result<PumpStatus>::failure({ErrorCategory::PlatformFailure, "WindowsMessageHandler"});
    }
    return Result<PumpStatus>::success(m_isQuitRequested ? PumpStatus::QuitRequested : PumpStatus::Running);
}

/// @brief Event Queueの失敗を次回Pumpの診断へ伝える
void WindowsWindowSystem::report_event_failure() noexcept
{
    m_hasEventFailure = true;
}

/// @brief noexcept の Window Procedure から例外の発生だけを保存する
void WindowsWindowSystem::report_handler_failure() noexcept
{
    m_hasHandlerFailure = true;
}

/// @brief 明示破棄後にWindowの借用を解除する
void WindowsWindowSystem::release_window(WindowsWindow* a_window) noexcept
{
    // 別の Window からの解除で現在の借用を消さない
    if (m_active == a_window)
    {
        m_active = nullptr;
    }
}

/// @brief Main Window破棄後の再生成をWM_QUIT消費前から禁止する
void WindowsWindowSystem::mark_quit_requested() noexcept
{
    m_isQuitRequested = true;
}
} // namespace

/// @brief Windows用WindowSystemを生成する
Result<std::unique_ptr<WindowSystem>> create_windows_window_system(Clock &a_clock)
{
    return Result<std::unique_ptr<WindowSystem>>::success(std::make_unique<WindowsWindowSystem>(a_clock));
}

/// @brief Windows実装のWindowから有効なHWNDを借用する
Result<void*> borrow_windows_window_handle(Window& a_window)
{
    auto* window = dynamic_cast<WindowsWindow*>(&a_window);
    if (!window || !window->native_handle())
    {
        return Result<void*>::failure({ErrorCategory::InvalidArgument, "borrow_windows_window_handle"});
    }
    if (!window->is_owner_thread())
    {
        return Result<void*>::failure({ErrorCategory::WrongThread, "borrow_windows_window_handle"});
    }
    return Result<void*>::success(window->native_handle());
}

/// @brief Windows 実装にだけ外部 Message Handler を接続する
Result<WindowsMessageHandlerToken> register_windows_message_handler(Window& a_window,
                                                                     windowsMessageHandler a_handler)
{
    auto* window = dynamic_cast<WindowsWindow*>(&a_window);
    if (!window)
    {
        return Result<WindowsMessageHandlerToken>::failure(
            {ErrorCategory::InvalidArgument, "register_windows_message_handler"});
    }
    return window->register_handler(std::move(a_handler));
}

/// @brief 登録時の Window と世代が一致する Handler を解除する
Result<void> unregister_windows_message_handler(Window& a_window, WindowsMessageHandlerToken a_token)
{
    auto* window = dynamic_cast<WindowsWindow*>(&a_window);
    if (!window)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "unregister_windows_message_handler"});
    }
    return window->unregister_handler(a_token);
}
} // namespace cue

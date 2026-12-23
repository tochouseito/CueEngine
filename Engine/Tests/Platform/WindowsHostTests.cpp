#include <WindowsHost/WindowsHost.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <latch>
#include <memory>
#include <stop_token>
#include <string_view>
#include <thread>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <DX12/DX12Backend.h>
#include <DX12/DX12QueuePool.h>
#include <DX12/DX12RenderDevice.h>
#include <DX12/DX12SwapChain.h>
#include <Jobs/JobSystem.h>
#include <Passes/PresentToSwapChainPass.h>
#include <Platform/Windows/WindowsPlatform.h>

namespace
{
/// @brief 再構築した表示 Pass の個数と GPU 記録時の実寸法を Thread 間で共有する
struct ResizePassStats final
{
    std::atomic<std::uint64_t> executions = 0;
    std::atomic<std::uint64_t> dimensions = 0;
    std::atomic<std::uint64_t> instances = 0;
};

/// @brief 標準表示 Pass の実描画を保ったまま Context の寸法を観測する
class ResizeDisplayPass final : public cue::FrameGraphPass
{
  public:
    /// @brief Test が所有する統計を Graph の寿命だけ借用する
    explicit ResizeDisplayPass(ResizePassStats &a_stats) noexcept : m_stats(&a_stats)
    {
    }

    /// @brief 表示 Pass の診断名を返す
    [[nodiscard]] const char *name() const noexcept override
    {
        return "ResizeDisplay";
    }

    /// @brief BackBuffer を使用する Graphics Queue を選ぶ
    [[nodiscard]] cue::QueueType type() const noexcept override
    {
        return cue::QueueType::Graphics;
    }

    /// @brief Graph ごとの Pipeline と Resource Handle を標準 Pass に構築させる
    [[nodiscard]] cue::Result<void> setup(cue::FrameGraphBuilder &a_builder) override
    {
        return m_present.setup(a_builder);
    }

    /// @brief 表示元と BackBuffer の Resource 宣言を標準 Pass に委ねる
    [[nodiscard]] cue::Result<void> describe_resources(cue::FrameGraphBuilder &a_builder) override
    {
        return m_present.describe_resources(a_builder);
    }

    /// @brief 成功した GPU 記録だけを数え、Graph の寸法を原子的に公開する
    [[nodiscard]] cue::Result<void> execute(cue::FrameGraphContext &a_context) override
    {
        auto result = m_present.execute(a_context);
        if (result.has_value())
        {
            const auto dimensions = (static_cast<std::uint64_t>(a_context.width()) << 32) | a_context.height();
            m_stats->dimensions.store(dimensions);
            m_stats->executions.fetch_add(1);
        }
        return result;
    }

  private:
    ResizePassStats *m_stats = nullptr;
    cue::PresentToSwapChainPass m_present;
};

/// @brief Window の現在の Client Area を一つの比較値へ変換する
[[nodiscard]] std::uint64_t pack_size(cue::WindowSize a_size) noexcept
{
    return (static_cast<std::uint64_t>(a_size.width) << 32) | a_size.height;
}

/// @brief Win32 の確定寸法と Window の通知寸法に合う Pass が実行されるまで Pump を進める
[[nodiscard]] bool wait_for_display(cue::WindowsHost &a_host, const ResizePassStats &a_stats, HWND a_handle,
                                    const cue::Window &a_window, std::uint64_t a_afterExecution,
                                    std::uint64_t a_minInstances)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline)
    {
        auto step = a_host.step();
        if (!step.has_value() || !*step.try_value())
        {
            return false;
        }
        RECT client{};
        auto progress = a_host.frame_progress();
        if (!GetClientRect(a_handle, &client) || !progress.has_value())
        {
            return false;
        }
        const cue::WindowSize actual{static_cast<std::uint32_t>(client.right - client.left),
                                     static_cast<std::uint32_t>(client.bottom - client.top)};
        if (actual.width > 0 && actual.height > 0 && pack_size(a_window.client_size()) == pack_size(actual) &&
            a_stats.executions.load() > a_afterExecution && a_stats.dimensions.load() == pack_size(actual) &&
            a_stats.instances.load() >= a_minInstances && progress.try_value()->updateThreadId != std::thread::id{} &&
            progress.try_value()->renderThreadId != std::thread::id{})
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

/// @brief 最小化で新規 Frame が止まっても既存の CPU Callback 完了だけを待つ
[[nodiscard]] bool wait_for_idle(cue::WindowsHost &a_host, HWND a_handle)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline)
    {
        auto step = a_host.step();
        auto progress = a_host.frame_progress();
        if (!step.has_value() || !*step.try_value() || !progress.has_value())
        {
            return false;
        }
        if (IsIconic(a_handle) && progress.try_value()->updatedFrames == progress.try_value()->submittedFrames &&
            progress.try_value()->renderedFrames == progress.try_value()->submittedFrames)
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

/// @brief 不正な Window 設定で部分生成物を残さず停止することを確認する
int test_failed_initialization()
{
    cue::WindowsHost host({{"", {320, 240}}, {}, {}});
    auto result = host.initialize();
    if (result.has_value() || result.try_error()->category != cue::ErrorCategory::InvalidArgument)
    {
        return 1;
    }
    if (!host.shutdown().has_value() || !host.shutdown().has_value())
    {
        return 2;
    }
    if (host.initialize().has_value())
    {
        return 3;
    }
    return 0;
}

/// @brief 起動前に Frame 先行数と BackBuffer 数の不正値を拒否する
int test_invalid_config()
{
    cue::WindowsHostConfig invalidFrame{{"Invalid Frame", {320, 240}}, {}, {}};
    invalidFrame.frame.maxFramesInFlight = 0;
    cue::WindowsHost frameHost(std::move(invalidFrame));
    auto frameResult = frameHost.initialize();
    if (frameResult.has_value() || frameResult.try_error()->category != cue::ErrorCategory::InvalidArgument ||
        !frameHost.shutdown().has_value())
    {
        return 1;
    }

    cue::WindowsHostConfig invalidPresentation{{"Invalid Presentation", {320, 240}}, {}, {}};
    invalidPresentation.presentation.bufferCount = 1;
    cue::WindowsHost presentationHost(std::move(invalidPresentation));
    auto presentationResult = presentationHost.initialize();
    if (presentationResult.has_value() ||
        presentationResult.try_error()->category != cue::ErrorCategory::InvalidArgument ||
        !presentationHost.shutdown().has_value())
    {
        return 2;
    }
    return 0;
}

/// @brief Window の表示、Thread 制約、二重停止を確認する
int test_window_lifecycle()
{
    cue::WindowsHostConfig config{{"CueWindowsHost Test", {320, 240}}, {1, false, 0}, {3, true, false}};
    cue::WindowsHost *borrowed = nullptr;
    int mainCalls = 0;
    const auto ownerId = std::this_thread::get_id();
    config.callbacks.main = [&](std::uint64_t a_frame, std::stop_token)
    {
        auto nested = borrowed->step();
        auto stopped = borrowed->shutdown();
        auto progress = borrowed->frame_progress();
        if (std::this_thread::get_id() != ownerId || nested.has_value() || stopped.has_value() ||
            !progress.has_value() || progress.try_value()->submittedFrames != a_frame ||
            nested.try_error()->category != cue::ErrorCategory::InvalidState ||
            stopped.try_error()->category != cue::ErrorCategory::InvalidState)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.host.main"});
        }
        ++mainCalls;
        return cue::Result<void>::success();
    };
    cue::WindowsHost host(std::move(config));
    borrowed = &host;
    if (host.step().has_value() || host.frame_progress().has_value())
    {
        return 1;
    }
    if (!host.initialize().has_value())
    {
        return 2;
    }
    if (host.initialize().has_value())
    {
        return 3;
    }

    std::atomic<bool> rejectedOtherThread = false;
    std::thread worker([&] {
        auto stepResult = host.step();
        auto stopResult = host.shutdown();
        rejectedOtherThread = !stepResult.has_value() &&
                              stepResult.try_error()->category == cue::ErrorCategory::WrongThread &&
                              !stopResult.has_value() &&
                              stopResult.try_error()->category == cue::ErrorCategory::WrongThread;
    });
    worker.join();
    if (!rejectedOtherThread)
    {
        return 4;
    }

    // 表示 / GPU 枠が未準備なら step は Pump へ戻る。Frame 完了数で進行を検証する
    const auto frameDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < frameDeadline)
    {
        auto current = host.frame_progress();
        if (!current.has_value())
        {
            return 8;
        }
        if (current.try_value()->renderedFrames >= 2)
        {
            break;
        }
        auto stepResult = host.step();
        if (!stepResult.has_value() || !*stepResult.try_value())
        {
            return 5;
        }
    }
    auto progressResult = host.frame_progress();
    if (!progressResult.has_value() ||
        progressResult.try_value()->renderedFrames != 2 || mainCalls != 2)
    {
        return 8;
    }
    if (!host.shutdown().has_value() || !host.shutdown().has_value())
    {
        return 6;
    }
    if (host.step().has_value() || host.frame_progress().has_value())
    {
        return 7;
    }
    return 0;
}

/// @brief 既定の Worker 構成で複数回の描画提出と Present が完了する
int test_worker_frame_progress()
{
    cue::WindowsHost host({{"CueWindowsHost Worker Test", {320, 240}}, {}, {}});
    if (!host.initialize().has_value())
    {
        return 1;
    }

    bool hasRendered = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline && !hasRendered)
    {
        auto stepResult = host.step();
        auto progressResult = host.frame_progress();
        if (!stepResult.has_value() || !*stepResult.try_value() || !progressResult.has_value())
        {
            return 2;
        }
        hasRendered = progressResult.try_value()->renderedFrames >= 3;
        if (!hasRendered)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (!host.shutdown().has_value())
    {
        return 3;
    }
    return hasRendered ? 0 : 4;
}

/// @brief 上位機能が借用を解除できなかった停止では Window を保持し、次の停止で回収する
int test_callback_shutdown_retry()
{
    cue::Window* borrowed = nullptr;
    int attempts = 0;
    cue::WindowsHostConfig config{{"Shutdown Callback Test", {320, 240}}, {1, false, 0}, {}};
    config.callbacks.initializeWindow = [&](cue::Window& a_window)
    {
        borrowed = &a_window;
        return cue::Result<void>::success();
    };
    config.callbacks.shutdownWindow = [&]()
    {
        ++attempts;
        return attempts == 1
                   ? cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.shutdown_pending"})
                   : cue::Result<void>::success();
    };
    cue::WindowsHost host(std::move(config));
    if (!host.initialize().has_value())
    {
        return 1;
    }
    auto first = host.shutdown();
    if (first.has_value() || first.try_error()->operation != "Test.shutdown_pending" || attempts != 1 || !borrowed ||
        borrowed->state() != cue::WindowState::Visible || host.step().has_value())
    {
        return 2;
    }
    if (!host.shutdown().has_value() || attempts != 2 || !host.shutdown().has_value() || attempts != 2)
    {
        return 3;
    }
    return 0;
}

/// @brief 最大化、最小化、復帰と連続 Resize を実 Window から送り GPU 表示寸法を確認する
int test_resize_presentation(bool a_usesWorkers)
{
    ResizePassStats stats;
    cue::Window *borrowed = nullptr;
    const auto ownerId = std::this_thread::get_id();
    cue::WindowsHostConfig config{
        {a_usesWorkers ? "CueWindowsHost Resize Worker" : "CueWindowsHost Resize Single", {320, 240}},
        {1, a_usesWorkers, 0},
        {3, false, false}};
    config.callbacks.initializeWindow = [&](cue::Window &a_window)
    {
        borrowed = &a_window;
        return a_window.state() == cue::WindowState::Created
                   ? cue::Result<void>::success()
                   : cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.resize.window"});
    };
    config.graph.displayPassFactory = [&]() -> std::unique_ptr<cue::FrameGraphPass>
    {
        stats.instances.fetch_add(1);
        return std::make_unique<ResizeDisplayPass>(stats);
    };
    cue::WindowsHost host(std::move(config));
    if (!host.initialize().has_value() || !borrowed)
    {
        return 1;
    }
    const HWND handle =
        FindWindowW(nullptr, a_usesWorkers ? L"CueWindowsHost Resize Worker" : L"CueWindowsHost Resize Single");
    if (!handle || GetWindowThreadProcessId(handle, nullptr) != GetCurrentThreadId() ||
        !wait_for_display(host, stats, handle, *borrowed, 0, 1))
    {
        return 2;
    }
    auto display = host.display_info();
    if (!display.has_value() || display.try_value()->monitorName.empty() || display.try_value()->dpi == 0 ||
        display.try_value()->resolution.width == 0 || display.try_value()->resolution.height == 0)
    {
        return 10;
    }
    auto initialProgress = host.frame_progress();
    if (!initialProgress.has_value())
    {
        return 2;
    }
    const auto initialInstances = stats.instances.load();

    // 最大化で Client Area が変わるまで、Window 操作と GPU 記録の双方を進める
    const auto beforeMaximize = stats.executions.load();
    const auto initialSize = borrowed->client_size();
    ShowWindow(handle, SW_MAXIMIZE);
    if (!wait_for_display(host, stats, handle, *borrowed, beforeMaximize, initialInstances + 1) ||
        !IsZoomed(handle) ||
        pack_size(borrowed->client_size()) == pack_size(initialSize))
    {
        return 3;
    }

    // 最小化を Pump した後で先行 Render を排出し、その間は新しい GPU Pass を記録しない
    ShowWindow(handle, SW_MINIMIZE);
    if (!wait_for_idle(host, handle))
    {
        return 4;
    }
    const auto pausedExecutions = stats.executions.load();
    for (int index = 0; index < 12; ++index)
    {
        auto step = host.step();
        if (!step.has_value() || !*step.try_value())
        {
            return 5;
        }
    }
    if (stats.executions.load() != pausedExecutions)
    {
        return 5;
    }

    // 元の Window を維持したまま復帰し、新しい Graph の表示 Pass を使用する
    const auto beforeRestore = stats.executions.load();
    ShowWindow(handle, SW_RESTORE);
    if (!wait_for_display(host, stats, handle, *borrowed, beforeRestore, 1) || IsIconic(handle))
    {
        return 6;
    }
    const auto restored = borrowed->client_size();

    // 同じ Pump 前の複数通知では最新寸法を採用し、旧 Graph の寸法を記録しない
    ShowWindow(handle, SW_SHOWNORMAL);
    if (!SetWindowPos(handle, nullptr, 0, 0, 480, 360, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) ||
        !SetWindowPos(handle, nullptr, 0, 0, 540, 400, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) ||
        !SetWindowPos(handle, nullptr, 0, 0, 600, 440, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE))
    {
        return 7;
    }
    const auto beforeResize = stats.executions.load();
    const auto beforeResizeInstances = stats.instances.load();
    if (!wait_for_display(host, stats, handle, *borrowed, beforeResize, beforeResizeInstances + 1) ||
        pack_size(borrowed->client_size()) == pack_size(restored))
    {
        return 8;
    }
    auto progress = host.frame_progress();
    if (!progress.has_value() || progress.try_value()->updateThreadId == std::thread::id{} ||
        progress.try_value()->renderThreadId == std::thread::id{} ||
        (progress.try_value()->updateThreadId != ownerId) != a_usesWorkers ||
        (progress.try_value()->renderThreadId != ownerId) != a_usesWorkers ||
        progress.try_value()->updateThreadId != initialProgress.try_value()->updateThreadId ||
        progress.try_value()->renderThreadId != initialProgress.try_value()->renderThreadId ||
        progress.try_value()->renderedFrames <= initialProgress.try_value()->renderedFrames ||
        !host.shutdown().has_value() || IsWindow(handle))
    {
        return 9;
    }
    return 0;
}

/// @brief 低 FPS の待機中も Message を処理し、採用 Main では最新入力を参照する
int test_input_during_frame_wait(bool a_usesWorkers)
{
    constexpr UINT k_inputMessage = WM_APP + 38;
    HWND handle = nullptr;
    cue::Window *window = nullptr;
    cue::WindowsMessageHandlerToken handler;
    int latestInput = 0;
    int mainCalls = 0;
    std::chrono::steady_clock::time_point firstMain;
    cue::WindowsHostConfig config{{"CueWindowsHost Input Pacing", {160, 120}}, {2, a_usesWorkers, 1}, {}};
    // bootstrap の先行を無効にし、次周期通知後に最新入力を採用する経路を確認する
    config.frame.maxUpdateLeadFrames = 0;
    config.callbacks.initializeWindow = [&](cue::Window &a_window)
    {
        window = &a_window;
        auto native = cue::borrow_windows_window_handle(a_window);
        if (!native.has_value())
        {
            return cue::Result<void>::failure(*native.try_error());
        }
        handle = static_cast<HWND>(*native.try_value());
        auto registered = cue::register_windows_message_handler(a_window,
                                                                [&](const cue::WindowsMessage &a_message)
                                                                {
                                                                    if (a_message.message == k_inputMessage)
                                                                    {
                                                                        latestInput =
                                                                            static_cast<int>(a_message.wParam);
                                                                        return cue::WindowsMessageResult{true, 0};
                                                                    }
                                                                    return cue::WindowsMessageResult{};
                                                                });
        if (!registered.has_value())
        {
            return cue::Result<void>::failure(*registered.try_error());
        }
        handler = registered.take_value();
        return cue::Result<void>::success();
    };
    config.callbacks.shutdownWindow = [&]()
    {
        return handler.generation != 0 ? cue::unregister_windows_message_handler(*window, handler)
                                       : cue::Result<void>::success();
    };
    config.callbacks.main = [&](std::uint64_t a_frame, std::stop_token)
    {
        ++mainCalls;
        if (a_frame == 0)
        {
            firstMain = std::chrono::steady_clock::now();
        }
        else if (a_frame != 1 || latestInput != 2 ||
                 std::chrono::steady_clock::now() - firstMain < std::chrono::milliseconds(950))
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.host.input_pacing"});
        }
        return cue::Result<void>::success();
    };
    // Message / Main の順序だけを検証する。GPU 描画と Resize は既存 Test で確認する
    config.callbacks.recordFrame = [](std::uint64_t, std::stop_token, const cue::FrameCallback &)
    { return cue::Result<void>::success(); };
    cue::WindowsHost host(std::move(config));
    if (!host.initialize().has_value() || !host.step().has_value() || mainCalls != 1 || !handle)
    {
        return 1;
    }
    if (!PostMessageW(handle, k_inputMessage, 1, 0))
    {
        return 2;
    }
    auto waiting = host.step();
    if (!waiting.has_value() || !*waiting.try_value() || latestInput != 1 || mainCalls != 1)
    {
        return 3;
    }
    if (!PostMessageW(handle, k_inputMessage, 2, 0))
    {
        return 4;
    }
    const auto deadline = firstMain + std::chrono::seconds(2);
    while (mainCalls < 2 && std::chrono::steady_clock::now() < deadline)
    {
        auto step = host.step();
        if (!step.has_value() || !*step.try_value())
        {
            return 5;
        }
    }
    if (mainCalls != 2 || !PostMessageW(handle, WM_CLOSE, 0, 0))
    {
        return 6;
    }
    const auto closeStart = std::chrono::steady_clock::now();
    auto closed = host.step();
    if (!closed.has_value() || *closed.try_value() || mainCalls != 2 ||
        std::chrono::steady_clock::now() - closeStart >= std::chrono::milliseconds(250) || !host.shutdown().has_value())
    {
        return 7;
    }
    return 0;
}

/// @brief 実 Window と SwapChain の再生成後も Frame を進め、非対応のモニターから操作可能な状態へ戻す
int test_display_settings(bool a_tryExclusive)
{
    cue::WindowsHostConfig config{{"Cue Display Test", {320, 240}}, {1, false, 60}, {2, false, false}};
    config.gpu = {1, 1};
    cue::Window *window = nullptr;
    config.callbacks.initializeWindow = [&](cue::Window &a_window)
    {
        window = &a_window;
        return cue::Result<void>::success();
    };
    cue::WindowsHost host(std::move(config));
    const auto logError = [](const cue::Error &a_error)
    {
        std::fprintf(stderr, "Display operation=%s category=%u native=%lld\n", a_error.operation.c_str(),
                     static_cast<unsigned>(a_error.category), static_cast<long long>(a_error.nativeCode));
    };
    const auto initialized = host.initialize();
    if (!initialized.has_value())
    {
        logError(*initialized.try_error());
        return 1;
    }
    if (!window)
    {
        return 1;
    }
    // 実機と WARP のどちらでも、起動時の選択と任意機能の状態が矛盾しない
    using F = cue::HardwareFeature;
    using R = cue::HardwareReason;
    const auto initial = host.hardware_snapshot();
    const auto gpu = initial.status(F::GraphicsDevice);
    const auto logFeature = [](const char *a_name, cue::HardwareFeatureStatus a_status)
    {
        std::fprintf(stderr, "Display %s supported=%d available=%d requested=%d enabled=%d reason=%u\n", a_name,
                     a_status.isSupported, a_status.isAvailable, a_status.isRequested, a_status.isEnabled,
                     static_cast<unsigned>(a_status.reason));
    };
    if (!gpu.isRequested || (!gpu.isEnabled && gpu.reason != R::SoftwareFallback) ||
        !initial.status(F::HighResolutionTimer).isRequested || initial.status(F::Tearing).isEnabled ||
        !initial.status(F::Keyboard).isRequested || !initial.status(F::Mouse).isRequested)
    {
        logFeature("GPU", gpu);
        logFeature("Timer", initial.status(F::HighResolutionTimer));
        logFeature("Tearing", initial.status(F::Tearing));
        logFeature("Keyboard", initial.status(F::Keyboard));
        logFeature("Mouse", initial.status(F::Mouse));
        return 11;
    }
    const auto step = [&]()
    {
        const auto result = host.step();
        if (!result.has_value())
        {
            logError(*result.try_error());
            return false;
        }
        if (!*result.try_value())
        {
            std::fprintf(stderr, "Display window closed during step\n");
            return false;
        }
        return true;
    };
    const auto apply = [&](cue::DisplaySettings a_value)
    {
        std::fprintf(stderr, "Display request mode=%u size=%ux%u monitor=%u vsync=%d tearing=%d\n",
                     static_cast<unsigned>(a_value.mode), a_value.width, a_value.height, a_value.monitor,
                     a_value.isVSyncEnabled, a_value.isTearingAllowed);
        const auto requested = host.request_display_settings(a_value);
        if (!requested.has_value())
        {
            logError(*requested.try_error());
            return false;
        }
        // WARP や仮想デスクトップでは Pump 回数から表示枠の準備完了を判断できない
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (host.has_pending_performance_settings() && std::chrono::steady_clock::now() < deadline)
        {
            if (!step())
            {
                return false;
            }
        }
        if (host.has_pending_performance_settings())
        {
            std::fprintf(stderr, "Display timed out draining the previous settings\n");
            return false;
        }
        // Resize 通知の処理だけで step が戻る場合もある。新設定で描画が完了してから寸法を検査する
        const auto before = host.frame_progress();
        if (!before.has_value())
        {
            logError(*before.try_error());
            return false;
        }
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (!step())
            {
                return false;
            }
            const auto progress = host.frame_progress();
            if (!progress.has_value())
            {
                logError(*progress.try_error());
                return false;
            }
            if (progress.try_value()->renderedFrames > before.try_value()->renderedFrames)
            {
                const auto size = window->client_size();
                const auto display = host.display_settings();
                std::fprintf(stderr, "Display applied mode=%u client=%ux%u monitor=%u\n",
                             static_cast<unsigned>(display.mode), size.width, size.height, display.monitor);
                return true;
            }
        }
        std::fprintf(stderr, "Display timed out waiting for the first rendered frame\n");
        return false;
    };
    if (!apply({640, 360, 60, cue::DisplayMode::Borderless, 0, 0, 4, 3}) ||
        host.display_settings().mode != cue::DisplayMode::Borderless)
    {
        return 2;
    }
    if (a_tryExclusive)
    {
        const auto handle = cue::borrow_windows_window_handle(*window);
        if (!handle.has_value())
        {
            logError(*handle.try_error());
            return 9;
        }
        // 排他テストを明示した場合だけ前面化を試し、他の画面が前面なら失敗の要因を記録する
        const auto hwnd = static_cast<HWND>(*handle.try_value());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
        while (GetForegroundWindow() != hwnd && std::chrono::steady_clock::now() < deadline)
        {
            if (!step())
            {
                return 10;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
        std::fprintf(stderr, "Exclusive test foreground=%d, focused=%d, visible=%d\n",
                     GetForegroundWindow() == hwnd, window->is_focused(), IsWindowVisible(hwnd));
        const auto output = window->display_info();
        if (!output.has_value())
        {
            logError(*output.try_error());
            return 6;
        }
        const auto size = output.try_value()->resolution;
        if (!apply({size.width, size.height, 60, cue::DisplayMode::Fullscreen}))
        {
            return 7;
        }
        std::fprintf(stderr, "Display requested exclusive %ux%u, effective mode %u\n", size.width, size.height,
                     static_cast<unsigned>(host.display_settings().mode));
        if (host.display_settings().mode != cue::DisplayMode::Fullscreen)
        {
            return 8;
        }
    }
    if (!apply({480, 360, 90, cue::DisplayMode::Windowed, 0, 0, 16, 9, true}) ||
        window->client_size().width != 480 || window->client_size().height != 360)
    {
        return 3;
    }
    // VSync の有効時は Tearing を使わない。解除時は要求と Device の両方に従う
    const auto vsync = host.hardware_snapshot().status(F::Tearing);
    if (vsync.isAvailable || vsync.isEnabled || (vsync.isSupported && vsync.reason != R::Incompatible))
    {
        logFeature("VSync Tearing", vsync);
        return 12;
    }
    if (!apply({480, 360, 90, cue::DisplayMode::Windowed, 0, 0, 16, 9, false, true}))
    {
        return 13;
    }
    const auto tearing = host.hardware_snapshot().status(F::Tearing);
    if (!tearing.isRequested || tearing.isEnabled != tearing.isAvailable ||
        (!tearing.isEnabled && tearing.reason != R::Unsupported && tearing.reason != R::InitializationFailed))
    {
        logFeature("Windowed Tearing", tearing);
        return 14;
    }
    if (!apply({640, 480, 60, cue::DisplayMode::Windowed, 256}) || host.display_settings().monitor != 0 ||
        host.display_settings().width != window->client_size().width || host.display_settings().width > 640 ||
        host.display_settings().height != window->client_size().height || host.display_settings().height > 480)
    {
        return 4;
    }
    const auto stopped = host.shutdown();
    if (!stopped.has_value())
    {
        logError(*stopped.try_error());
        return 5;
    }
    return 0;
}

/// @brief 描画失敗の原因を保持し、停止後に Callback を再実行しない
int test_render_failure()
{
    cue::WindowsHostConfig config{{"Render failure", {160, 120}}, {1, false, 0}, {}};
    config.presentation.isWaitableEnabled = false;
    config.gpu = {1, 1};
    int calls = 0;
    config.callbacks.recordFrame = [&](std::uint64_t, std::stop_token, const cue::FrameCallback &)
    {
        ++calls;
        return cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "Test.render"});
    };
    cue::WindowsHost host(std::move(config));
    if (!host.initialize().has_value())
    {
        return 1;
    }
    const auto failed = host.step();
    if (failed.has_value() || failed.try_error()->operation != "Test.render")
    {
        return 2;
    }
    const auto stopped = host.shutdown();
    if (!stopped.has_value() && stopped.try_error()->operation != "Test.render")
    {
        return 3;
    }
    return host.shutdown().has_value() && !host.step().has_value() && calls == 1 ? 0 : 4;
}

/// @brief GPU を明示的に停止し、単一 Thread でも二枠を投入してから Pump へ戻ることを確認する
int test_single_gpu_overlap(bool a_closeWhileWaiting)
{
    cue::WindowsHostConfig config{{"GPU overlap", {320, 240}}, {2, false, 0}, {3, false, false}};
    config.presentation.isWaitableEnabled = false;
    config.gpu = {2, 2};
    Microsoft::WRL::ComPtr<ID3D12Fence> gate;
    ID3D12CommandQueue *queue = nullptr;
    HWND handle = nullptr;
    config.callbacks.initializeWindow = [&](cue::Window &a_window)
    {
        auto native = cue::borrow_windows_window_handle(a_window);
        if (!native.has_value())
        {
            return cue::Result<void>::failure(*native.try_error());
        }
        handle = static_cast<HWND>(*native.try_value());
        return cue::Result<void>::success();
    };
    bool rendererReady = false;
    int mainCalls = 0;
    config.callbacks.isRendererReady = [&] { return cue::Result<bool>::success(rendererReady); };
    config.callbacks.main = [&](std::uint64_t, std::stop_token)
    {
        ++mainCalls;
        return cue::Result<void>::success();
    };
    config.callbacks.initializeRenderer = [&](cue::IBackend &a_backend, std::uint32_t, std::uint32_t)
    {
        auto *backend = dynamic_cast<cue::dx12::DX12Backend *>(&a_backend);
        if (!backend || FAILED(backend->get_resource_context()->device.device()->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                                                             IID_PPV_ARGS(&gate))))
        {
            return cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "Test.gate"});
        }
        auto *graphics = dynamic_cast<cue::dx12::DX12GpuCommandQueue *>(backend->get_swap_chain()->graphics_queue());
        queue = graphics ? graphics->command_queue() : nullptr;
        return queue ? cue::Result<void>::success()
                     : cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.queue"});
    };
    cue::WindowsHost host(std::move(config));
    if (!host.initialize().has_value() || !host.step().has_value() || mainCalls != 0 ||
        FAILED(queue->Wait(gate.Get(), 1)))
    {
        return 1;
    }
    // 失敗経路でも Queue を必ず解放し、Host の停止を有限時間で完了させる
    std::jthread release(
        [&](std::stop_token a_stop)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!a_stop.stop_requested() && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            static_cast<void>(gate->Signal(1));
        });
    rendererReady = true;
    for (int index = 0; index < 2; ++index)
    {
        if (!host.step().has_value())
        {
            return 2;
        }
    }
    auto progress = host.frame_progress();
    auto stats = host.graph_performance();
    if (!progress.has_value() || progress.try_value()->submittedFrames != 2 || mainCalls != 2 || !stats.has_value() ||
        stats.try_value()->peakUnfinishedGpuFrames != 2 || gate->GetCompletedValue() != 0 ||
        stats.try_value()->mainGpuBlocked.totalSampleCount != 0 ||
        stats.try_value()->mainResourceBlocked.totalSampleCount != 1 ||
        stats.try_value()->gpuQueueBlocked.totalSampleCount != 0)
    {
        return 3;
    }
    const auto start = std::chrono::steady_clock::now();
    if (!host.step().has_value() || mainCalls != 2 ||
        std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(250))
    {
        return 4;
    }
    // 先行する描画を止めたまま、即時成功と実際に待機した確認を区別する
    const auto blocked = host.graph_performance();
    if (!blocked.has_value() || blocked.try_value()->mainGpuBlocked.totalSampleCount != 1 ||
        blocked.try_value()->mainGpuWait.totalSampleCount != 4 ||
        blocked.try_value()->mainGpuWait.totalDuration != blocked.try_value()->mainGpuBlocked.totalDuration)
    {
        return 7;
    }
    if (a_closeWhileWaiting)
    {
        if (!PostMessageW(handle, WM_CLOSE, 0, 0))
        {
            return 8;
        }
        auto closed = host.step();
        if (!closed.has_value() || *closed.try_value() || mainCalls != 2 || gate->GetCompletedValue() != 0 ||
            std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(250))
        {
            return 9;
        }
    }
    release.request_stop();
    release.join();
    if (a_closeWhileWaiting)
    {
        gate.Reset();
        return host.shutdown().has_value() ? 0 : 10;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (mainCalls < 3 && std::chrono::steady_clock::now() < deadline)
    {
        if (!host.step().has_value())
        {
            return 5;
        }
    }
    // Test 所有の Device 参照も Leak 検証より前に解放する
    gate.Reset();
    return mainCalls == 3 && host.shutdown().has_value() ? 0 : 6;
}

/// @brief Graph の準備中も Main が Close を配送し、Frame の実行前に Worker を回収することを検証する
int test_startup_graph_cancellation()
{
    const auto owner = std::this_thread::get_id();
    HWND handle = nullptr;
    bool didRunOnWorker = false;
    bool didStopOnOwner = false;
    cue::WindowsHostConfig config;
    config.window = {"Cue Startup Graph Cancellation", {320, 240}};
    config.logging.isFileEnabled = false;
    config.isStartupGraphPreparedInBackground = true;
    config.callbacks.initializeWindow = [&](cue::Window &a_window)
    {
        auto native = cue::borrow_windows_window_handle(a_window);
        if (!native.has_value())
            return cue::Result<void>::failure(*native.try_error());
        handle = static_cast<HWND>(*native.try_value());
        return cue::Result<void>::success();
    };
    config.graph.configure = [&](cue::FrameGraph &, cue::FrameGraphResourceHandle)
    {
        didRunOnWorker = std::this_thread::get_id() != owner;
        // Worker の同期 Message が Main の Pump で処理されることを待つ
        DWORD_PTR result = 0;
        if (!didRunOnWorker || !IsWindowVisible(handle) ||
            !SendMessageTimeoutW(handle, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG, 3000, &result))
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.host.startup_close"});
        return cue::Result<void>::success();
    };
    config.callbacks.shutdownWindow = [&]()
    {
        didStopOnOwner = std::this_thread::get_id() == owner && didRunOnWorker;
        return cue::Result<void>::success();
    };
    cue::WindowsHost host(std::move(config));
    if (!host.initialize().has_value())
        return 1;
    const auto stepped = host.step();
    if (!stepped.has_value() || *stepped.try_value() || host.frame_progress().has_value())
        return 2;
    if (!host.shutdown().has_value() || !didStopOnOwner)
        return 3;
    return 0;
}

/// @brief 起動資産の Worker が Window の表示中に実行され、Close による停止まで回収されることを検証する
int test_startup_content()
{
    const auto owner = std::this_thread::get_id();
    HWND handle = nullptr;
    bool didStop = false;
    bool didCreateBackend = false;
    std::latch stopHandled(1);
    cue::WindowsHostConfig config;
    config.window = {"Cue Startup Content Cancellation", {320, 240}};
    config.logging.isFileEnabled = false;
    config.callbacks.initializeWindow = [&](cue::Window &a_window)
    {
        auto native = cue::borrow_windows_window_handle(a_window);
        if (!native.has_value())
            return cue::Result<void>::failure(*native.try_error());
        handle = static_cast<HWND>(*native.try_value());
        return cue::Result<void>::success();
    };
    config.callbacks.prepareStartupContent = [&](std::stop_token a_stop)
    {
        std::stop_callback stop(a_stop, [&]() noexcept { stopHandled.count_down(); });
        DWORD_PTR result = 0;
        // 同期 Message の配送と StopToken による取消の両方を、実際の Window と専用 Worker で確認する
        if (std::this_thread::get_id() == owner || !IsWindowVisible(handle) ||
            !SendMessageTimeoutW(handle, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG, 3000, &result))
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.host.asset_close"});
        stopHandled.wait();
        didStop = true;
        return cue::Result<void>::success();
    };
    config.callbacks.createBackend = [&](cue::IFileSystem *, cue::Clock &)
    {
        didCreateBackend = true;
        return cue::Result<std::unique_ptr<cue::IBackend>>::failure(
            {cue::ErrorCategory::InvalidState, "Test.host.asset_backend"});
    };

    cue::WindowsHost host(std::move(config));
    if (!host.initialize().has_value() || !didStop || didCreateBackend)
        return 1;
    const auto stepped = host.step();
    if (!stepped.has_value() || *stepped.try_value() || host.frame_progress().has_value())
        return 2;
    return host.shutdown().has_value() ? 0 : 3;
}

/// @brief Update Thread が共有 Job を使っても、自身の Frame 進行は専用 Thread が担うことを検証する
int test_frame_jobs()
{
    const auto owner = std::this_thread::get_id();
    cue::JobSystem *jobs = nullptr;
    unsigned runtimeWorkerStops = 0;
    std::atomic<bool> ranOnSeparateWorker = false;
    std::atomic<bool> hasStopCallback = false;
    std::atomic<bool> wasNestedShutdownRejected = false;
    std::atomic<bool> shouldWaitForJob = false;
    std::atomic<bool> hasPendingFrameJob = false;
    std::atomic<bool> wasPendingFrameJobRun = false;
    std::latch stopHandled(1);
    cue::WindowsHostConfig config;
    config.window = {"Cue Frame Jobs", {320, 240}};
    config.frame = {2, true, 0};
    config.logging.isFileEnabled = false;
    config.jobWorkerCount = 1;
    config.callbacks.shutdownRuntimeWorkers = [&]
    {
        ++runtimeWorkerStops;
        if (!jobs || jobs->worker_count() == 1)
            return cue::Result<void>::success();
        return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.host.runtime_workers"});
    };
    config.callbacks.update = [&](std::uint64_t a_frame, std::stop_token)
    {
        if (a_frame != 0)
        {
            if (!shouldWaitForJob.exchange(false))
                return cue::Result<void>::success();
            auto pending = jobs->submit([&](std::stop_token)
            {
                wasPendingFrameJobRun = true;
                return cue::Result<void>::success();
            });
            if (!pending.has_value())
                return cue::Result<void>::failure(*pending.try_error());
            hasPendingFrameJob = true;
            return jobs->wait(*pending.try_value());
        }
        const auto update = std::this_thread::get_id();
        auto submitted = jobs->submit([&, update](std::stop_token)
        {
            const auto worker = std::this_thread::get_id();
            ranOnSeparateWorker = worker != update && worker != owner;
            return cue::Result<void>::success();
        });
        return submitted.has_value() ? jobs->wait(*submitted.try_value())
                                     : cue::Result<void>::failure(*submitted.try_error());
    };

    cue::WindowsHost host(std::move(config));
    if (host.job_system().has_value() || !host.initialize().has_value())
        return 1;
    auto scheduler = host.job_system();
    auto sameScheduler = host.job_system();
    if (!scheduler.has_value() || !sameScheduler.has_value() || *scheduler.try_value() != *sameScheduler.try_value())
        return 2;
    jobs = *scheduler.try_value();
    if (!host.hardware_snapshot().status(cue::HardwareFeature::JobWorkers).isEnabled)
    {
        return 20;
    }
    if (jobs->worker_count() != 1)
        return 3;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline)
    {
        auto stepped = host.step();
        auto progress = host.frame_progress();
        if (!stepped.has_value() || !*stepped.try_value() || !progress.has_value())
            return 4;
        const auto &frame = *progress.try_value();
        if (frame.renderedFrames > 0)
        {
            if (!ranOnSeparateWorker || frame.updateThreadId == owner || frame.renderThreadId == owner ||
                frame.updateThreadId == frame.renderThreadId)
                return 5;
            auto task = jobs->submit([&](std::stop_token a_stop)
            {
                // 停止通知の実行中に Host を再度閉じても中途状態を破棄しない
                const std::stop_callback onStop(a_stop, [&]()
                {
                    wasNestedShutdownRejected = !host.shutdown().has_value() && !host.step().has_value();
                    stopHandled.count_down();
                });
                hasStopCallback = true;
                stopHandled.wait();
                return cue::Result<void>::success();
            });
            if (!task.has_value())
                return 6;
            while (!hasStopCallback && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (!hasStopCallback)
                return 7;
            shouldWaitForJob = true;
            while (!hasPendingFrameJob && std::chrono::steady_clock::now() < deadline)
            {
                auto duringWait = host.step();
                if (!duringWait.has_value() || !*duringWait.try_value())
                    return 8;
            }
            if (!hasPendingFrameJob || !host.shutdown().has_value() || !wasNestedShutdownRejected ||
                wasPendingFrameJobRun || host.job_system().has_value())
                return 9;
            if (!host.shutdown().has_value() || runtimeWorkerStops != 1)
                return 11;
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return 10;
}

/// @brief CTest の失敗出力に検査名と戻り値を残し、再現時の分岐を特定する
[[nodiscard]] int report_failure(const char *a_test, int a_code)
{
    std::fprintf(stderr, "WindowsHostTests %s failed: %d\n", a_test, a_code);
    return a_code;
}
} // namespace

/// @brief 実 Window 上で WindowsHost の生成と停止を検証する
int main(int a_count, char **a_arguments)
{
    if (a_count == 2 && std::string_view(a_arguments[1]) == "--display")
    {
        const int result = test_display_settings(false);
        return result == 0 ? 0 : report_failure("display", result);
    }
    if (a_count == 2 && std::string_view(a_arguments[1]) == "--display-exclusive")
    {
        const int result = test_display_settings(true);
        return result == 0 ? 0 : report_failure("display exclusive", result);
    }
    if (a_count == 2 && std::string_view(a_arguments[1]) == "--startup-content")
    {
        const int result = test_startup_content();
        return result == 0 ? 0 : report_failure("startup content", 100 + result);
    }
    if (a_count == 2 && std::string_view(a_arguments[1]) == "--startup-graph")
    {
        const int result = test_startup_graph_cancellation();
        return result == 0 ? 0 : report_failure("startup graph cancellation", 80 + result);
    }
    if (a_count == 2 && std::string_view(a_arguments[1]) == "--frame-jobs")
    {
        const int result = test_frame_jobs();
        return result == 0 ? 0 : report_failure("frame jobs", 90 + result);
    }
    // CTest は時間上限を検証単位ごとに設ける。引数なしの実行は全経路を通す
    const std::string_view mode = a_count == 2 ? a_arguments[1] : "";
    if (a_count > 2 || (!mode.empty() && mode != "--lifecycle" && mode != "--wait-stop" && mode != "--pacing" &&
                        mode != "--resize"))
    {
        return report_failure("invalid mode", 1);
    }
    if (mode.empty() || mode == "--lifecycle")
    {
        if (const int result = test_single_gpu_overlap(false); result != 0)
        {
            return report_failure("single GPU overlap", 70 + result);
        }
        if (const int result = test_failed_initialization(); result != 0)
        {
            return report_failure("initialization", 10 + result);
        }
        if (const int result = test_invalid_config(); result != 0)
        {
            return report_failure("config", 15 + result);
        }
        if (const int result = test_window_lifecycle(); result != 0)
        {
            return report_failure("lifecycle", 20 + result);
        }
        if (const int result = test_worker_frame_progress(); result != 0)
        {
            return report_failure("worker", 30 + result);
        }
        if (const int result = test_callback_shutdown_retry(); result != 0)
        {
            return report_failure("shutdown retry", 40 + result);
        }
    }
    if (mode.empty() || mode == "--wait-stop")
    {
        if (const int result = test_single_gpu_overlap(true); result != 0)
        {
            return report_failure("close during GPU wait", result);
        }
        if (const int result = test_render_failure(); result != 0)
        {
            return report_failure("render failure", result);
        }
    }
    for (const bool usesWorkers : {false, true})
    {
        if (mode.empty() || mode == "--pacing")
        {
            if (const int result = test_input_during_frame_wait(usesWorkers); result != 0)
            {
                return report_failure(usesWorkers ? "input pacing worker" : "input pacing single", 60 + result);
            }
        }
        if (mode.empty() || mode == "--resize")
        {
            if (const int result = test_resize_presentation(usesWorkers); result != 0)
            {
                return report_failure(usesWorkers ? "resize worker" : "resize single", 50 + result);
            }
        }
    }
    return 0;
}

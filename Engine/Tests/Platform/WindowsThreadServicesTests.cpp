#include <Platform/Windows/WindowsPlatform.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace
{
/// @brief Routine の最初の命令から UTF-8 名を確認でき、不正名では Routine が起動しないことを検証する
int test_thread_names(cue::ThreadFactory &a_factory)
{
    auto named = a_factory.start([](std::stop_token) -> cue::Result<void>
    {
        PWSTR description = nullptr;
        const auto status = GetThreadDescription(GetCurrentThread(), &description);
        const std::unique_ptr<wchar_t, decltype(&LocalFree)> owned(description, LocalFree);
        if (FAILED(status) || !owned || std::wstring_view(owned.get()) != L"Cue.更新")
        {
            return cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "Test.ThreadDescription", status});
        }
        return cue::Result<void>::success();
    }, "Cue.更新");
    if (!named.has_value() || !(*named.try_value())->join().has_value())
    {
        return 1;
    }

    // 不正な UTF-8 と、Windows 側で値が途中で切れる埋め込み NUL を異常入力として扱う
    std::atomic<bool> didRun = false;
    const auto routine = [&](std::stop_token)
    {
        didRun = true;
        return cue::Result<void>::success();
    };
    for (const auto name : {std::string_view{"\xC3\x28"}, std::string_view{"Cue\0Worker", 10}})
    {
        const auto rejected = a_factory.start(routine, name);
        if (rejected.has_value() || rejected.try_error()->category != cue::ErrorCategory::InvalidArgument || didRun)
        {
            return 2;
        }
    }
    return 0;
}

/// @brief Thread ごとの Timer が互いを上書きせず、Sleep 中の停止を即座に解除する
int test_timer_isolation(cue::WindowsThreadServices &a_services)
{
    std::atomic<bool> isSleeping = false;
    cue::WaitStatus stoppedStatus = cue::WaitStatus::TimedOut;
    const auto begin = std::chrono::steady_clock::now();
    std::jthread sleeper(
        [&](std::stop_token a_token)
        {
            isSleeping = true;
            isSleeping.notify_all();
            stoppedStatus = a_services.waiter->sleep_for(std::chrono::seconds(10), a_token);
        });
    isSleeping.wait(false);
    // 同じ Waiter を Main と Worker が借用しても別々の Timer を使用する
    if (a_services.waiter->sleep_for(std::chrono::milliseconds(20), {}) != cue::WaitStatus::TimedOut)
    {
        return 1;
    }
    const auto afterSleep = std::chrono::steady_clock::now();
    sleeper.request_stop();
    sleeper.join();
    if (stoppedStatus != cue::WaitStatus::Stopped || afterSleep - begin < std::chrono::milliseconds(20) ||
        std::chrono::steady_clock::now() - afterSleep > std::chrono::seconds(1))
    {
        return 2;
    }
    // 停止 Event の状態が次の Sleep へ残らないことを同じ Thread で確認する
    std::stop_source stopped;
    stopped.request_stop();
    if (a_services.waiter->sleep_for(std::chrono::seconds(1), stopped.get_token()) != cue::WaitStatus::Stopped ||
        a_services.waiter->sleep_for(std::chrono::milliseconds(1), {}) != cue::WaitStatus::TimedOut)
    {
        return 3;
    }
    return 0;
}

/// @brief 通知の先行、停止、Routine失敗がHostへ伝わることを確認する
int run_tests()
{
    // 実装を一括生成し、各 Service の契約を同じ所有期間で検証する
    auto servicesResult = cue::create_windows_thread_services();
    if (!servicesResult.has_value())
    {
        return 1;
    }
    auto services = servicesResult.take_value();
    // 同じ Thread で生成した Service は、待機に実際に使う Timer の種別を共有する
    const auto repeated = cue::create_windows_thread_services();
    if (!repeated.has_value() || repeated.try_value()->hasHighResolutionTimer != services.hasHighResolutionTimer)
    {
        return 19;
    }
    if (const auto result = test_thread_names(*services.threadFactory); result != 0)
    {
        return 30 + result;
    }
    if (const auto result = test_timer_isolation(services); result != 0)
    {
        return 20 + result;
    }

    // Clock は後戻りしない時刻を返す
    const auto firstTime = services.clock->now();
    const auto secondTime = services.clock->now();
    if (firstTime > secondTime)
    {
        return 2;
    }

    // 待機開始前に行った通知も世代差から検知できる
    const auto generation = services.waiter->generation();
    services.waiter->notify_all();
    if (services.waiter->wait_for_change(generation, std::chrono::seconds(1), {}) != cue::WaitStatus::Notified)
    {
        return 3;
    }

    // 停止済み Token は長い Sleep に入る前に反映される
    std::stop_source stopSource;
    stopSource.request_stop();
    if (services.waiter->sleep_for(std::chrono::seconds(1), stopSource.get_token()) != cue::WaitStatus::Stopped)
    {
        return 4;
    }

    // Worker 待機中の停止と、二度目の join の結果を確認する
    std::atomic<bool> wasStopped = false;
    auto threadResult = services.threadFactory->start([&](std::stop_token a_stopToken) {
        const auto observedGeneration = services.waiter->generation();
        wasStopped = services.waiter->wait_for_change(observedGeneration, std::chrono::seconds(10), a_stopToken) ==
                     cue::WaitStatus::Stopped;
        return cue::Result<void>::success();
    });
    if (!threadResult.has_value())
    {
        return 5;
    }
    auto thread = threadResult.take_value();
    thread->request_stop();
    if (!thread->join().has_value() || !wasStopped || !thread->join().has_value())
    {
        return 6;
    }

    // Routine が返した Error は join の診断値として保持する
    auto failureThreadResult = services.threadFactory->start([](std::stop_token) {
        return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "TestRoutine.failure", 42});
    });
    if (!failureThreadResult.has_value())
    {
        return 7;
    }
    auto failureThread = failureThreadResult.take_value();
    auto failureResult = failureThread->join();
    if (failureResult.has_value() || failureResult.try_error()->nativeCode != 42)
    {
        return 8;
    }
    if (failureThread->join().has_value())
    {
        return 9;
    }

    // 例外と空 Routine も Worker 境界から成功として漏らさない
    auto exceptionThreadResult = services.threadFactory->start([](std::stop_token) -> cue::Result<void> {
        throw std::runtime_error("worker failure");
    });
    if (!exceptionThreadResult.has_value())
    {
        return 10;
    }
    auto exceptionThread = exceptionThreadResult.take_value();
    if (exceptionThread->join().has_value())
    {
        return 11;
    }

    if (services.threadFactory->start({}).has_value())
    {
        return 12;
    }

    // Window所有Threadのjoin待機中もWorkerからの同期Messageを処理する
    auto windowSystemResult = cue::create_windows_window_system();
    if (!windowSystemResult.has_value())
    {
        return 14;
    }
    auto windowSystem = windowSystemResult.take_value();
    auto windowResult = windowSystem->create_window({"Thread Join Message Test", {320, 240}});
    if (!windowResult.has_value())
    {
        return 15;
    }
    auto window = windowResult.take_value();
    auto handleResult = cue::borrow_windows_window_handle(*window);
    if (!handleResult.has_value())
    {
        return 16;
    }
    const auto handle = static_cast<HWND>(handleResult.take_value());
    auto messageThreadResult = services.threadFactory->start([handle](std::stop_token) {
        SendMessageW(handle, WM_NULL, 0, 0);
        return cue::Result<void>::success();
    });
    if (!messageThreadResult.has_value())
    {
        return 17;
    }
    auto messageThread = messageThreadResult.take_value();
    if (!messageThread->join().has_value())
    {
        return 17;
    }
    if (!window->destroy().has_value())
    {
        return 18;
    }
    window.reset();
    windowSystem.reset();

    // 通知がない通常の Sleep は時間切れとして返る
    if (services.waiter->sleep_for(std::chrono::milliseconds(16), {}) != cue::WaitStatus::TimedOut)
    {
        return 13;
    }
    return 0;
}
} // namespace

/// @brief Windowsの時間・Thread実装を検証する
int main()
{
    return run_tests();
}

#include <Platform/Windows/WindowsPlatform.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#include <intrin.h>
#include <windows.h>

#include <Foundation/Windows/UtfConversion.h>

namespace cue
{
namespace
{
/// @brief 現在の Thread に UTF-16 名を設定し、API がない環境では無名で継続する
HRESULT set_current_thread_description(const std::wstring &a_description) noexcept
{
    // Windows 10 1607 でも取得できる KernelBase の Export を使い、API を必須 Import にしない
    static const auto setDescription = []() noexcept
    {
        const auto module = GetModuleHandleW(L"KernelBase.dll");
        const auto address = module ? GetProcAddress(module, "SetThreadDescription") : nullptr;
        return std::bit_cast<decltype(&SetThreadDescription)>(address);
    }();
    return setDescription ? setDescription(GetCurrentThread(), a_description.c_str()) : S_OK;
}

/// @brief 同じ Thread 内の Timer を再利用し、複数 Thread の待機期限を混線させない
class ThreadTimer final
{
  public:
    /// @brief 高精度 Timer と取消 Event を所有し、未対応 OS では通常 Timer へ戻す
    ThreadTimer() noexcept
    {
        // 待機に使う Thread 固有の Timer を生成する
        m_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_MODIFY_STATE | SYNCHRONIZE);
        m_isHighResolution = m_timer != nullptr;
        if (!m_timer)
        {
            // 待機に使う Thread 固有の Timer を生成する
            m_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_MODIFY_STATE | SYNCHRONIZE);
        }
        m_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    /// @brief Thread の終了時に取消 Callback の借用を残さず Handle を解放する
    ~ThreadTimer()
    {
        if (m_timer)
        {
            CloseHandle(m_timer);
        }
        if (m_stop)
        {
            CloseHandle(m_stop);
        }
    }

    ThreadTimer(const ThreadTimer &) = delete;
    ThreadTimer &operator=(const ThreadTimer &) = delete;

    /// @brief 取消待機にも使用できる Timer の精度を返す
    [[nodiscard]] bool has_high_resolution() const noexcept
    {
        return m_isHighResolution && m_stop;
    }

    /// @brief 相対期限を 100 ns 単位で切り上げ、通知に短縮されず停止だけを受け付ける
    [[nodiscard]] std::optional<WaitStatus> sleep(std::chrono::nanoseconds a_duration, std::stop_token a_token) noexcept
    {
        if (!m_timer || !m_stop || !ResetEvent(m_stop))
        {
            return std::nullopt;
        }
        LARGE_INTEGER due{};
        // Windows Timer 用の負の相対期限へ待機時間を換算する
        const auto count = a_duration.count();
        due.QuadPart = -(count / 100 + (count % 100 != 0));
        if (!SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE))
        {
            return std::nullopt;
        }
        // Callback は ThreadTimer より先に破棄し、別 Thread の取消完了まで Handle を維持する
        std::stop_callback cancelled(a_token, [this]() noexcept { SetEvent(m_stop); });
        const HANDLE handles[] = {m_stop, m_timer};
        const DWORD result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (a_token.stop_requested() || result == WAIT_OBJECT_0)
        {
            CancelWaitableTimer(m_timer);
            return WaitStatus::Stopped;
        }
        return result == WAIT_OBJECT_0 + 1 ? std::optional{WaitStatus::TimedOut} : std::nullopt;
    }

  private:
    HANDLE m_timer = nullptr;
    HANDLE m_stop = nullptr;
    bool m_isHighResolution = false;
};

/// @brief 診断と実際の待機で同じ Timer を参照し、Main と Worker の期限を分離する
[[nodiscard]] ThreadTimer &current_thread_timer() noexcept
{
    thread_local ThreadTimer timer;
    return timer;
}

/// @brief Worker終了待ちの間も呼出Thread宛てのWindow Messageを処理する
Result<void> wait_for_thread_with_messages(HANDLE a_thread)
{
    // DXGIの同期SendMessageをRender Workerから受けられるよう、join前にMessage Queueを回す
    bool hasQuitMessage = false;
    int quitCode = 0;
    // Worker 終了待ちの間も Window Message の配送を止めない
    for (;;)
    {
        const DWORD waitStatus = MsgWaitForMultipleObjectsEx(1, &a_thread, INFINITE, QS_ALLINPUT,
                                                              MWMO_INPUTAVAILABLE);
        if (waitStatus == WAIT_OBJECT_0)
        {
            break;
        }
        if (waitStatus != WAIT_OBJECT_0 + 1)
        {
            const DWORD nativeCode = GetLastError();
            if (hasQuitMessage)
            {
                PostQuitMessage(quitCode);
            }
            return Result<void>::failure({ErrorCategory::PlatformFailure, "Thread.join.wait", nativeCode});
        }

        // WM_QUITはWindowSystemが終了状態として扱うため、join完了後にQueueへ戻す
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        {
            if (message.message == WM_QUIT)
            {
                hasQuitMessage = true;
                quitCode = static_cast<int>(message.wParam);
                continue;
            }
            TranslateMessage(&message);
            // 取得済み Message を対象 Window の Procedure へ配送する
            DispatchMessageW(&message);
        }
    }
    if (hasQuitMessage)
    {
        PostQuitMessage(quitCode);
    }
    return Result<void>::success();
}

class WindowsWaiter final : public Waiter
{
public:
    /// @brief 現在の通知世代を返す
    [[nodiscard]] std::uint64_t generation() const noexcept override
    {
        std::lock_guard lock(m_mutex);
        return m_generation;
    }

    /// @brief 世代更新と通知を同じLock境界で同期する
    void notify_all() noexcept override
    {
        // 状態変更の世代を進め、待機中の全 Thread に通知する
        {
            std::lock_guard lock(m_mutex);
            ++m_generation;
        }
        m_condition.notify_all();
    }

    /// @brief 通知、時間切れ、停止要求まで待つ
    [[nodiscard]] WaitStatus wait_for_change(std::uint64_t a_observedGeneration,
                                             std::chrono::nanoseconds a_duration,
                                             std::stop_token a_stopToken) noexcept override
    {
        // 待機開始前の通知や停止要求を先に判定して不要な Sleep を避ける
        std::unique_lock lock(m_mutex);
        if (a_stopToken.stop_requested())
        {
            return WaitStatus::Stopped;
        }
        if (m_generation != a_observedGeneration)
        {
            return WaitStatus::Notified;
        }
        if (a_duration <= std::chrono::nanoseconds::zero())
        {
            return WaitStatus::TimedOut;
        }

        // Condition と Stop Token の両方で解除し、解除後に理由を判定する
        m_condition.wait_for(lock, a_stopToken, a_duration,
                             [this, a_observedGeneration]() { return m_generation != a_observedGeneration; });
        if (a_stopToken.stop_requested())
        {
            return WaitStatus::Stopped;
        }
        return m_generation != a_observedGeneration ? WaitStatus::Notified : WaitStatus::TimedOut;
    }

    /// @brief 通知で待機時間を短縮せず停止要求だけを受け付ける
    [[nodiscard]] WaitStatus sleep_for(std::chrono::nanoseconds a_duration,
                                       std::stop_token a_stopToken) noexcept override
    {
        // FPS 制御では通常通知で短縮せず、停止要求だけを割り込ませる
        if (a_stopToken.stop_requested())
        {
            return WaitStatus::Stopped;
        }
        if (a_duration <= std::chrono::nanoseconds::zero())
        {
            return WaitStatus::TimedOut;
        }
        if (auto status = current_thread_timer().sleep(a_duration, a_stopToken))
        {
            return *status;
        }
        // Native Timer が作れない場合も従来の停止可能な待機で継続する
        std::unique_lock lock(m_mutex);
        m_condition.wait_for(lock, a_stopToken, a_duration, []() { return false; });
        return a_stopToken.stop_requested() ? WaitStatus::Stopped : WaitStatus::TimedOut;
    }

    /// @brief 最終スピン中に SMT の実行資源へ配慮し、Scheduler に長い休止を依頼しない
    void relax() noexcept override
    {
#if defined(_M_IX86) || defined(_M_X64)
        _mm_pause();
#elif defined(_M_ARM64)
        __yield();
#else
        std::atomic_signal_fence(std::memory_order_relaxed);
#endif
    }

  private:
    mutable std::mutex m_mutex;
    std::condition_variable_any m_condition;
    std::uint64_t m_generation = 0;
};

class WindowsThread final : public Thread
{
public:
    /// @brief 指定された名前の設定結果を Factory へ返してから Routine を開始する
    WindowsThread(ThreadRoutine a_routine, std::wstring a_description,
                  std::optional<std::promise<HRESULT>> a_startup)
    {
        // Worker の Result と例外を保持し、join した Thread へ渡す
        m_thread = std::jthread([this, routine = std::move(a_routine), description = std::move(a_description),
                                 startup = std::move(a_startup)](std::stop_token a_stopToken) mutable
        {
            try
            {
                if (startup)
                {
                    const auto named = set_current_thread_description(description);
                    startup->set_value(named);
                    startup.reset();
                    if (FAILED(named))
                    {
                        return;
                    }
                }
                // Worker の通常失敗と例外を共通の終了結果へ保持する
                auto result = routine(a_stopToken);
                if (!result.has_value())
                {
                    std::lock_guard lock(m_resultMutex);
                    m_error = *result.try_error();
                }
            }
            catch (...)
            {
                std::lock_guard lock(m_resultMutex);
                m_exception = std::current_exception();
            }
        });
    }

    /// @brief 停止要求後にWorkerの終了を待って破棄する
    ~WindowsThread() override
    {
        // 明示 join がなくても Routine の捕捉先より先に Worker を止める
        request_stop();
        if (m_thread.joinable())
        {
            m_thread.join();
        }
    }

    /// @brief Routineへ協調停止を通知する
    void request_stop() noexcept override
    {
        m_thread.request_stop();
    }

    /// @brief Workerの完了とRoutine結果を取得する
    [[nodiscard]] Result<void> join() override
    {
        // 自分自身を join できず、成功した join だけ完了済みとして記録する
        if (!m_isJoined)
        {
            if (std::this_thread::get_id() == m_thread.get_id())
            {
                return Result<void>::failure({ErrorCategory::WrongThread, "Thread.join.self"});
            }
            try
            {
                // Main Thread の join でも Message Pump を継続する
                auto waitResult = wait_for_thread_with_messages(static_cast<HANDLE>(m_thread.native_handle()));
                if (!waitResult.has_value())
                {
                    return waitResult;
                }
                m_thread.join();
                m_isJoined = true;
            }
            catch (const std::system_error& exception)
            {
                return Result<void>::failure({ErrorCategory::PlatformFailure, "Thread.join", exception.code().value()});
            }
        }

        // join 後に Worker が保存した失敗を優先順位付きで返す
        std::lock_guard lock(m_resultMutex);
        if (m_exception)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Thread.routine.exception"});
        }
        if (m_error)
        {
            return Result<void>::failure(*m_error);
        }
        return Result<void>::success();
    }

    /// @brief 診断用のWorker識別子を返す
    [[nodiscard]] std::thread::id id() const noexcept override
    {
        return m_thread.get_id();
    }

private:
    std::mutex m_resultMutex;
    std::optional<Error> m_error;
    std::exception_ptr m_exception;
    std::jthread m_thread;
    bool m_isJoined = false;
};

class WindowsThreadFactory final : public ThreadFactory
{
public:
    /// @brief Routineを別Threadで開始して所有Handleを返す
    [[nodiscard]] Result<std::unique_ptr<Thread>> start(ThreadRoutine a_routine) override
    {
        return start(std::move(a_routine), {});
    }

    /// @brief 名前を所有 UTF-16 へ変換し、設定成功後に Worker の所有権を公開する
    [[nodiscard]] Result<std::unique_ptr<Thread>> start(ThreadRoutine a_routine, std::string_view a_name) override
    {
        // Routine がなければ Thread を起動せず、呼出側へ入力失敗を返す
        using threadResult = Result<std::unique_ptr<Thread>>;
        if (!a_routine)
        {
            return threadResult::failure({ErrorCategory::InvalidArgument, "ThreadFactory.start"});
        }
        try
        {
            std::wstring description;
            std::optional<std::promise<HRESULT>> startup;
            std::future<HRESULT> descriptionResult;
            if (!a_name.empty())
            {
                // NUL 終端の API で設定名が切り詰められないよう、変換前に埋め込み NUL を拒否する
                if (a_name.find('\0') != std::string_view::npos)
                {
                    return threadResult::failure({ErrorCategory::InvalidArgument, "ThreadFactory.start.name"});
                }
                auto converted = utf8_to_utf16(a_name);
                if (!converted.has_value())
                {
                    return threadResult::failure(*converted.try_error());
                }
                description = converted.take_value();
                startup.emplace();
                descriptionResult = startup->get_future();
            }
            // Thread の一意所有権を抽象 Interface として返す
            std::unique_ptr<Thread> thread =
                std::make_unique<WindowsThread>(std::move(a_routine), std::move(description), std::move(startup));
            if (descriptionResult.valid())
            {
                // 失敗時は Routine が開始されず、一時 Owner の破棄で Thread を回収する
                const auto named = descriptionResult.get();
                if (FAILED(named))
                {
                    return threadResult::failure({ErrorCategory::PlatformFailure, "SetThreadDescription", named});
                }
            }
            return threadResult::success(std::move(thread));
        }
        catch (const std::system_error& exception)
        {
            return threadResult::failure(
                {ErrorCategory::PlatformFailure, "ThreadFactory.start", exception.code().value()});
        }
        catch (const std::exception&)
        {
            return threadResult::failure({ErrorCategory::PlatformFailure, "ThreadFactory.start"});
        }
    }
};
} // namespace

Result<std::unique_ptr<ThreadFactory>> create_windows_thread_factory()
{
    using factoryResult = Result<std::unique_ptr<ThreadFactory>>;
    try
    {
        return factoryResult::success(std::make_unique<WindowsThreadFactory>());
    }
    catch (const std::exception &)
    {
        return factoryResult::failure({ErrorCategory::PlatformFailure, "ThreadFactory.create"});
    }
}

Result<std::unique_ptr<Waiter>> create_windows_waiter()
{
    try
    {
        return Result<std::unique_ptr<Waiter>>::success(std::make_unique<WindowsWaiter>());
    }
    catch (const std::exception &)
    {
        return Result<std::unique_ptr<Waiter>>::failure({ErrorCategory::PlatformFailure, "WindowsWaiter.create"});
    }
}

/// @brief WindowsのFrame制御用Serviceを一括生成する
Result<WindowsThreadServices> create_windows_thread_services()
{
    // 時計・待機点・Worker Factory を同じ所有単位で生成する
    try
    {
        // Service の寿命は返した構造体の Owner が管理する
        WindowsThreadServices services{};
        services.clock = create_clock();
        services.waiter = std::make_unique<WindowsWaiter>();
        services.threadFactory = std::make_unique<WindowsThreadFactory>();
        services.hasHighResolutionTimer = current_thread_timer().has_high_resolution();
        return Result<WindowsThreadServices>::success(std::move(services));
    }
    catch (const std::exception&)
    {
        return Result<WindowsThreadServices>::failure({ErrorCategory::PlatformFailure, "WindowsThreadServices.create"});
    }
}
} // namespace cue

#include <Jobs/JobSystem.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include <Foundation/CpuMemory.h>
#include <Jobs/RuntimeServices.h>
#include <Platform/Windows/WindowsPlatform.h>

namespace
{
using cue::JobHandle;
using cue::JobStatus;
using cue::JobSystem;
using cue::Result;

#define CUE_JOB_CHECK(a_expression)                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(a_expression))                                                                                           \
        {                                                                                                              \
            std::fprintf(stderr, "JobSystem test line %d: %s\n", __LINE__, #a_expression);                             \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief Test が要求した状態を観測できた場合だけ成功とする
[[nodiscard]] bool has_status(JobSystem &a_system, const JobHandle &a_job, JobStatus a_expected)
{
    const auto status = a_system.status(a_job);
    return status.has_value() && *status.try_value() == a_expected;
}

/// @brief Worker なしで先行 Job を合流させ、投入上限は実行完了後に回復することを確認する
int test_inline(cue::WindowsThreadServices &a_services)
{
    const auto caller = std::this_thread::get_id();
    std::vector<int> executed;
    auto created = JobSystem::create({0, 3}, *a_services.threadFactory, *a_services.waiter);
    CUE_JOB_CHECK(created.has_value());
    auto system = created.take_value();
    CUE_JOB_CHECK(system->worker_count() == 0);
    // 単独の同期実行から Engine の Job 経路へ差し替えても完了まで呼出側に戻らない
    auto services = cue::make_runtime_services(*system);
    CUE_JOB_CHECK(services.execute([](std::stop_token)
                                   {
                                       if (!JobSystem::is_executing_job())
                                       {
                                           return Result<void>::failure({cue::ErrorCategory::InvalidState, "job"});
                                       }
                                       return Result<void>::success();
                                   }).has_value());

    const auto record = [&](int a_value)
    {
        return [&, value = a_value](std::stop_token)
        {
            if (std::this_thread::get_id() != caller)
            {
                return Result<void>::failure({cue::ErrorCategory::WrongThread, "JobTest.inline_thread"});
            }
            executed.push_back(value);
            return Result<void>::success();
        };
    };
    auto left = system->submit(record(1));
    auto right = system->submit(record(2));
    CUE_JOB_CHECK(left.has_value() && right.has_value());
    const std::array dependencies{*left.try_value(), *right.try_value(), *left.try_value()};
    auto joined = system->submit(record(3), dependencies);
    CUE_JOB_CHECK(joined.has_value());
    CUE_JOB_CHECK(!system->submit(record(4)).has_value());
    CUE_JOB_CHECK(executed.empty() && has_status(*system, *joined.try_value(), JobStatus::Pending));
    CUE_JOB_CHECK(system->wait(*joined.try_value()).has_value());
    CUE_JOB_CHECK(executed.size() == 3 && executed[0] + executed[1] == 3 && executed.back() == 3);
    CUE_JOB_CHECK(has_status(*system, *left.try_value(), JobStatus::Succeeded));
    CUE_JOB_CHECK(has_status(*system, *right.try_value(), JobStatus::Succeeded));

    // 完了済み Handle を依存に指定しても、同じ Job を再実行せずに容量を再利用できる
    auto next = system->submit(record(4), dependencies);
    CUE_JOB_CHECK(next.has_value() && system->wait(*next.try_value()).has_value());
    CUE_JOB_CHECK(executed.size() == 4 && executed.back() == 4);
    auto triedNestedWait = system->submit([&](std::stop_token)
    {
        // Job 内で完了 Handle を待つ呼出しも拒否し、Worker を占有したままの待機を防ぐ
        if (system->wait(*next.try_value()).has_value())
        {
            return Result<void>::failure({cue::ErrorCategory::InvalidState, "JobTest.worker_wait"});
        }
        return Result<void>::success();
    });
    CUE_JOB_CHECK(triedNestedWait.has_value() && system->wait(*triedNestedWait.try_value()).has_value());
    CUE_JOB_CHECK(!system->status({}).has_value() && !system->wait({}).has_value());
    const std::array invalidDependency{JobHandle{}};
    CUE_JOB_CHECK(!system->submit(record(5), invalidDependency).has_value());
    CUE_JOB_CHECK(!system->submit({}).has_value());
    CUE_JOB_CHECK(system->shutdown().has_value());
    return 0;
}

/// @brief Ready Queue の優先度と FIFO、解除された依存 Job の優先度を確認する
int test_priority(cue::WindowsThreadServices &a_services)
{
    using cue::JobPriority;
    auto created = JobSystem::create({0}, *a_services.threadFactory, *a_services.waiter);
    CUE_JOB_CHECK(created.has_value());
    auto system = created.take_value();
    std::vector<int> order;
    const auto record = [&](int a_value)
    {
        return [&, a_value](std::stop_token)
        {
            order.push_back(a_value);
            return Result<void>::success();
        };
    };
    auto low = system->submit(record(5), {}, JobPriority::Low);
    auto normal = system->submit(record(2));
    auto high = system->submit(record(1), {}, JobPriority::High);
    auto another = system->submit(record(4));
    CUE_JOB_CHECK(low.has_value() && normal.has_value() && high.has_value() && another.has_value());
    const std::array dependencies{*normal.try_value()};
    auto child = system->submit(record(3), dependencies, JobPriority::High);
    CUE_JOB_CHECK(child.has_value() && system->wait(*low.try_value()).has_value());
    CUE_JOB_CHECK(order == (std::vector{1, 2, 3, 4, 5}));
    return 0;
}

/// @brief 失敗 Error の保持、依存 Job の取消、同じ Worker での継続を確認する
int test_failures(cue::WindowsThreadServices &a_services)
{
    std::atomic<bool> didRunSkipped = false;
    std::thread::id failedWorker;
    std::thread::id recoveredWorker;
    auto created = JobSystem::create({1}, *a_services.threadFactory, *a_services.waiter);
    CUE_JOB_CHECK(created.has_value());
    auto system = created.take_value();

    auto failed = system->submit([&](std::stop_token)
    {
        failedWorker = std::this_thread::get_id();
        return Result<void>::failure({cue::ErrorCategory::PlatformFailure, "JobTest.failure", 37});
    });
    CUE_JOB_CHECK(failed.has_value());
    const std::array dependencies{*failed.try_value()};
    auto skipped = system->submit([&](std::stop_token)
    {
        didRunSkipped.store(true);
        return Result<void>::success();
    }, dependencies);
    CUE_JOB_CHECK(skipped.has_value());
    const std::array transitiveDependencies{*skipped.try_value()};
    auto transitivelySkipped = system->submit([&](std::stop_token)
    {
        didRunSkipped.store(true);
        return Result<void>::success();
    }, transitiveDependencies);
    CUE_JOB_CHECK(transitivelySkipped.has_value());

    auto result = system->wait(*failed.try_value());
    CUE_JOB_CHECK(!result.has_value() && result.try_error()->operation == "JobTest.failure" &&
                  result.try_error()->nativeCode == 37);
    CUE_JOB_CHECK(has_status(*system, *failed.try_value(), JobStatus::Failed));
    CUE_JOB_CHECK(!system->wait(*skipped.try_value()).has_value());
    CUE_JOB_CHECK(has_status(*system, *skipped.try_value(), JobStatus::Cancelled));
    CUE_JOB_CHECK(!system->wait(*transitivelySkipped.try_value()).has_value());
    CUE_JOB_CHECK(has_status(*system, *transitivelySkipped.try_value(), JobStatus::Cancelled) && !didRunSkipped.load());

    auto threw = system->submit([](std::stop_token) -> Result<void> { throw std::runtime_error("Job test"); });
    CUE_JOB_CHECK(threw.has_value() && !system->wait(*threw.try_value()).has_value());
    CUE_JOB_CHECK(has_status(*system, *threw.try_value(), JobStatus::Failed));
    auto recovered = system->submit([&](std::stop_token)
    {
        recoveredWorker = std::this_thread::get_id();
        return Result<void>::success();
    });
    CUE_JOB_CHECK(recovered.has_value() && system->wait(*recovered.try_value()).has_value());
    CUE_JOB_CHECK(failedWorker != std::thread::id{} && failedWorker == recoveredWorker);
    CUE_JOB_CHECK(system->shutdown().has_value());

    auto foreignServices = cue::create_windows_thread_services();
    CUE_JOB_CHECK(foreignServices.has_value());
    auto &services = *foreignServices.try_value();
    auto foreign = JobSystem::create({0}, *services.threadFactory, *services.waiter);
    CUE_JOB_CHECK(foreign.has_value());
    auto &foreignSystem = **foreign.try_value();
    CUE_JOB_CHECK(!foreignSystem.status(*failed.try_value()).has_value());
    CUE_JOB_CHECK(!foreignSystem.wait(*failed.try_value()).has_value());
    const auto doNothing = [](std::stop_token) { return Result<void>::success(); };
    CUE_JOB_CHECK(!foreignSystem.submit(doNothing, dependencies).has_value());
    return 0;
}

/// @brief 独立した Job の同時実行と、実行し終えた Worker が次も使われることを確認する
int test_parallel_workers(cue::WindowsThreadServices &a_services)
{
    std::array<std::thread::id, 2> workers{};
    std::mutex mutex;
    std::condition_variable_any started;
    std::size_t arrived = 0;
    auto created = JobSystem::create({2}, *a_services.threadFactory, *a_services.waiter);
    CUE_JOB_CHECK(created.has_value());
    auto system = created.take_value();
    CUE_JOB_CHECK(system->worker_count() == workers.size());

    const auto meet = [&](std::size_t a_index)
    {
        return [&, index = a_index](std::stop_token a_stop)
        {
            std::unique_lock lock(mutex);
            workers[index] = std::this_thread::get_id();
            ++arrived;
            started.notify_all();
            // 片方だけ実行される異常でも無期限に停止しない
            if (!started.wait_for(lock, a_stop, std::chrono::seconds(3), [&]() { return arrived == workers.size(); }))
            {
                return Result<void>::failure({cue::ErrorCategory::InvalidState, "JobTest.parallel_workers"});
            }
            return Result<void>::success();
        };
    };
    auto left = system->submit(meet(0));
    auto right = system->submit(meet(1));
    CUE_JOB_CHECK(left.has_value() && right.has_value());
    CUE_JOB_CHECK(system->wait(*left.try_value()).has_value() && system->wait(*right.try_value()).has_value());
    CUE_JOB_CHECK(workers[0] != workers[1] && workers[0] != std::this_thread::get_id() &&
                  workers[1] != std::this_thread::get_id());

    auto next = system->submit([&](std::stop_token)
    {
        const auto id = std::this_thread::get_id();
        if (id != workers[0] && id != workers[1])
        {
            return Result<void>::failure({cue::ErrorCategory::InvalidState, "JobTest.worker_not_reused"});
        }
        return Result<void>::success();
    });
    CUE_JOB_CHECK(next.has_value() && system->wait(*next.try_value()).has_value());
    CUE_JOB_CHECK(system->shutdown().has_value());
    return 0;
}

/// @brief Queue から外した Job の Capture 解放を、別 Thread の状態確認まで保留する
struct ShutdownCapture final
{
    std::promise<void> &releasing;
    std::future<void> &canFinish;

    /// @brief Capture の生存中に完了状態が公開されないことを確認できるようにする
    ~ShutdownCapture()
    {
        releasing.set_value();
        (void)canFinish.wait_for(std::chrono::seconds(3));
    }
};

/// @brief 実行中の停止通知と、未実行 Job の捕捉先を解放してから取消を公開する順序を確認する
int test_shutdown(cue::WindowsThreadServices &a_services)
{
    std::promise<void> entered;
    auto started = entered.get_future();
    std::promise<void> releasing;
    auto captureReleasing = releasing.get_future();
    std::promise<void> observedCleanup;
    auto canFinishCleanup = observedCleanup.get_future();
    std::mutex mutex;
    std::condition_variable_any condition;
    std::atomic<bool> sawStop = false;
    bool didRunPending = false;
    auto created = JobSystem::create({1}, *a_services.threadFactory, *a_services.waiter);
    CUE_JOB_CHECK(created.has_value());
    auto system = created.take_value();
    auto active = system->submit([&](std::stop_token a_stop)
    {
        std::unique_lock lock(mutex);
        entered.set_value();
        condition.wait_for(lock, a_stop, std::chrono::seconds(3), []() { return false; });
        sawStop.store(a_stop.stop_requested());
        return Result<void>::success();
    });
    CUE_JOB_CHECK(active.has_value() && started.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    CUE_JOB_CHECK(has_status(*system, *active.try_value(), JobStatus::Running));

    auto held = std::make_shared<ShutdownCapture>(releasing, canFinishCleanup);
    const std::weak_ptr<ShutdownCapture> borrowed = held;
    auto pending = system->submit([&, value = std::move(held)](std::stop_token)
    {
        didRunPending = static_cast<bool>(value);
        return Result<void>::success();
    });
    CUE_JOB_CHECK(pending.has_value() && !borrowed.expired());

    bool wasPendingDuringCaptureRelease = false;
    std::jthread observer([&]()
    {
        if (captureReleasing.wait_for(std::chrono::seconds(3)) == std::future_status::ready)
        {
            wasPendingDuringCaptureRelease = has_status(*system, *pending.try_value(), JobStatus::Pending);
        }
        observedCleanup.set_value();
    });
    const auto stopped = system->request_stop();
    observer.join();
    CUE_JOB_CHECK(stopped.has_value() && wasPendingDuringCaptureRelease);
    const auto doNothing = [](std::stop_token) { return Result<void>::success(); };
    CUE_JOB_CHECK(!system->submit(doNothing).has_value());
    CUE_JOB_CHECK(system->shutdown().has_value() && system->shutdown().has_value());
    CUE_JOB_CHECK(sawStop.load() && !didRunPending && borrowed.expired());
    CUE_JOB_CHECK(has_status(*system, *pending.try_value(), JobStatus::Cancelled));
    CUE_JOB_CHECK(!system->wait(*pending.try_value()).has_value());
    return 0;
}

class FailSecondThreadFactory final : public cue::ThreadFactory
{
public:
    /// @brief 最初の Worker は実行し、二番目の開始だけを拒否する
    explicit FailSecondThreadFactory(cue::ThreadFactory &a_factory) : m_factory(a_factory)
    {
    }

    /// @brief 実 Worker の Loop から戻るまで追跡して開始失敗時の回収を検証する
    [[nodiscard]] Result<std::unique_ptr<cue::Thread>> start(cue::ThreadRoutine a_routine) override
    {
        if (++m_requested == 2)
        {
            return Result<std::unique_ptr<cue::Thread>>::failure(
                {cue::ErrorCategory::PlatformFailure, "JobTest.worker_creation"});
        }
        return m_factory.start([this, routine = std::move(a_routine)](std::stop_token a_stop)
        {
            auto result = routine(a_stop);
            m_hasExited.store(true);
            return result;
        });
    }

    /// @brief 開始済みの Worker が終了したことを確認する
    [[nodiscard]] bool has_exited() const noexcept
    {
        return m_hasExited.load();
    }

private:
    cue::ThreadFactory &m_factory;
    std::size_t m_requested = 0;
    std::atomic<bool> m_hasExited = false;
};

/// @brief Worker の一部を開始した後の失敗で、部分生成を公開せず回収することを確認する
int test_start_rollback(cue::WindowsThreadServices &a_services)
{
    FailSecondThreadFactory factory(*a_services.threadFactory);
    const auto failed = JobSystem::create({2}, factory, *a_services.waiter);
    CUE_JOB_CHECK(!failed.has_value() && failed.try_error()->operation == "JobTest.worker_creation");
    CUE_JOB_CHECK(factory.has_exited());
    const auto recovered = JobSystem::create({1}, *a_services.threadFactory, *a_services.waiter);
    CUE_JOB_CHECK(recovered.has_value() && (*recovered.try_value())->shutdown().has_value());
    return 0;
}
} // namespace

/// @brief 実 Worker と単一呼出 Thread の両方で Job System の公開契約を検証する
int main()
{
    for (const auto test : {test_inline, test_priority, test_failures, test_parallel_workers, test_shutdown,
                            test_start_rollback})
    {
        auto services = cue::create_windows_thread_services();
        CUE_JOB_CHECK(services.has_value());
        if (const int result = test(*services.try_value()); result != 0)
        {
            return result;
        }
        // Job と外部 Handle をすべて破棄した時点で、停止した Worker の依存配列も返却する
        const auto stats = cue::cpu_memory_statistics(cue::CpuMemoryUse::Job);
        CUE_JOB_CHECK(stats.pendingBytes == 0 && stats.allocatedBytes == 0);
    }
    CUE_JOB_CHECK(cue::cpu_memory_statistics(cue::CpuMemoryUse::Job).peakAllocatedBytes > 0);
    return 0;
}

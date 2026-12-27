#include <Jobs/JobSystem.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <iterator>
#include <list>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include <Foundation/CpuMemory.h>
#include <Foundation/ScopedFlag.h>
#include <Platform/Waiter.h>

namespace cue
{
namespace detail
{
// 古い Handle が保持されている間も、別 System の所有識別子が同じ Address になるのを防ぐ
struct JobOwner final
{
};

using jobQueue = std::list<std::shared_ptr<JobRecord>>;

struct JobRecord final
{
    std::shared_ptr<const JobOwner> owner;
    ThreadRoutine routine;
    JobPriority priority = JobPriority::Normal;
    JobStatus status = JobStatus::Pending;
    std::optional<Error> error;
    std::size_t prerequisites = 0;
    bool hasFailedPrerequisite = false;
    jobQueue::iterator position;
    // 子 Job は全依存の完了まで待機 Queue が保持する。停止後の完了処理では参照しない
    // 終了処理は予算が満杯でも実行するため、空の Vector も構築せず reset で返す
    std::optional<std::pmr::vector<JobRecord *>> dependents{std::in_place, cpu_memory_resource(CpuMemoryUse::Job)};
};
} // namespace detail

namespace
{
using detail::JobRecord;
using detail::jobQueue;

constexpr auto k_waitDuration = std::chrono::hours(24);
constexpr auto *k_submissionStopped = "JobSystem.submit.stopped";
constexpr auto *k_cancelledOnStop = "JobSystem.cancelled";
thread_local bool g_isExecutingJob = false;

/// @brief 公開済みの Job が実行予定から外れているか判定する
bool is_complete(JobStatus a_status) noexcept
{
    return a_status != JobStatus::Pending && a_status != JobStatus::Running;
}

/// @brief 失敗元 Job の診断と実行前の取消を区別して返す
Result<void> completed_result(const JobRecord &a_job)
{
    if (a_job.status == JobStatus::Succeeded)
        return Result<void>::success();
    if (a_job.status == JobStatus::Failed)
    {
        return Result<void>::failure(a_job.error ? *a_job.error
                                                 : Error{ErrorCategory::PlatformFailure, "JobSystem.routine_exception"});
    }
    return Result<void>::failure({ErrorCategory::InvalidState, a_job.hasFailedPrerequisite
                                                                  ? "JobSystem.dependency_failed"
                                                                  : k_cancelledOnStop});
}
} // namespace

struct JobSystem::State final
{
    /// @brief Worker と待機中の呼出側だけが使う実行状態を構成する
    State(JobSystemDesc a_desc, Waiter &a_waiter) : desc(a_desc), waiter(a_waiter)
    {
    }

    /// @brief Queue の先頭を実行中へ移す。呼出側が mutex を保持する
    std::shared_ptr<JobRecord> take_ready()
    {
        const auto readyQueue = std::ranges::find_if(ready, [](const auto &a_queue) { return !a_queue.empty(); });
        if (readyQueue == ready.end())
        {
            return {};
        }
        auto job = std::move(readyQueue->front());
        readyQueue->pop_front();
        job->status = JobStatus::Running;
        return job;
    }

    /// @brief Lock を外して Routine を実行し、完了後に依存先を起床させる
    void execute(const std::shared_ptr<JobRecord> &a_job, bool a_isInline)
    {
        std::optional<Error> error;
        auto outcome = JobStatus::Cancelled;
        {
            ScopedFlag executing(g_isExecutingJob);
            // 所有先のデストラクタが再入しても Mutex を保持しないよう、Capture は公開前に解放する
            auto routine = std::move(a_job->routine);
            a_job->routine = nullptr;
            if (!a_job->hasFailedPrerequisite)
            {
                try
                {
                    auto result = routine(stop.get_token());
                    outcome = result.has_value() ? JobStatus::Succeeded : JobStatus::Failed;
                    if (auto *failure = result.try_error())
                        error.emplace(std::move(*failure));
                }
                catch (...)
                {
                    // 例外時は結果参照まで診断文字列を確保せず、Worker を継続する
                    outcome = JobStatus::Failed;
                }
            }
        }
        {
            std::lock_guard lock(mutex);
            a_job->error = std::move(error);
            a_job->status = outcome;
            --outstanding;
            if (a_isInline)
                isInlineExecuting = false;
            if (!isStopping)
            {
                for (auto *dependent : *a_job->dependents)
                {
                    dependent->hasFailedPrerequisite |= outcome != JobStatus::Succeeded;
                    if (--dependent->prerequisites == 0)
                    {
                        auto &queue = ready[static_cast<std::size_t>(dependent->priority)];
                        queue.splice(queue.end(), blocked, dependent->position);
                    }
                }
            }
            // 依存元の Handle は残り得るので、完了後の関連先配列を保持しない
            a_job->dependents.reset();
        }
        waiter.notify_all();
    }

    /// @brief 同じ Worker で実行可能な Job を繰り返し処理し、空の間は通知を待つ
    Result<void> worker_loop(std::stop_token a_stop)
    {
        while (!a_stop.stop_requested())
        {
            const auto generation = waiter.generation();
            std::shared_ptr<JobRecord> job;
            {
                std::lock_guard lock(mutex);
                if (isStopping)
                    break;
                job = take_ready();
            }
            if (job)
                execute(job, false);
            else
                (void)waiter.wait_for_change(generation, k_waitDuration, a_stop);
        }
        return Result<void>::success();
    }

    const JobSystemDesc desc;
    Waiter &waiter;
    const std::shared_ptr<const detail::JobOwner> owner = std::make_shared<const detail::JobOwner>();
    std::stop_source stop;
    std::mutex mutex;
    std::array<jobQueue, static_cast<std::size_t>(JobPriority::Low) + 1> ready;
    jobQueue blocked;
    std::size_t outstanding = 0;
    bool isStopping = false;
    bool isInlineExecuting = false;
};

JobHandle::JobHandle(std::shared_ptr<JobRecord> a_record) noexcept : m_record(std::move(a_record))
{
}

JobHandle::operator bool() const noexcept
{
    return static_cast<bool>(m_record);
}

JobSystem::JobSystem(CreateToken, JobSystemDesc a_desc, Waiter &a_waiter)
    : m_owner(std::this_thread::get_id()), m_state(std::make_unique<State>(a_desc, a_waiter))
{
}

JobSystem::~JobSystem()
{
    // Worker が参照する State を先に解放する事態を防ぐ
    if (std::this_thread::get_id() != m_owner || g_isExecutingJob)
        std::terminate();
    (void)shutdown();
}

Result<std::unique_ptr<JobSystem>> JobSystem::create(JobSystemDesc a_desc, ThreadFactory &a_factory, Waiter &a_waiter)
{
    using systemResult = Result<std::unique_ptr<JobSystem>>;
    if (g_isExecutingJob)
        return systemResult::failure({ErrorCategory::InvalidState, "JobSystem.create.reentry"});
    if (a_desc.maxOutstandingJobs == 0)
        return systemResult::failure({ErrorCategory::InvalidArgument, "JobSystem.create.capacity"});
    try
    {
        auto jobs = std::make_unique<JobSystem>(CreateToken{}, a_desc, a_waiter);
        jobs->m_workers.reserve(a_desc.workerCount);
        for (std::uint32_t index = 0; index < a_desc.workerCount; ++index)
        {
            auto started = a_factory.start(
                [state = jobs->m_state.get()](std::stop_token a_stop) { return state->worker_loop(a_stop); },
                "Cue.Job." + std::to_string(index));
            if (!started.has_value())
                return systemResult::failure(std::move(*started.try_error()));
            jobs->m_workers.push_back(started.take_value());
        }
        return systemResult::success(std::move(jobs));
    }
    catch (const std::exception &)
    {
        return systemResult::failure({ErrorCategory::PlatformFailure, "JobSystem.create.exception"});
    }
}

Result<JobHandle> JobSystem::submit(ThreadRoutine a_routine, std::span<const JobHandle> a_dependencies,
                                    JobPriority a_priority)
{
    using submitResult = Result<JobHandle>;
    if (!a_routine)
        return submitResult::failure({ErrorCategory::InvalidArgument, "JobSystem.submit.routine"});
    const auto priorityIndex = static_cast<std::size_t>(a_priority);
    if (priorityIndex >= m_state->ready.size())
    {
        return submitResult::failure({ErrorCategory::InvalidArgument, "JobSystem.submit.priority"});
    }

    try
    {
        // 外部の Handle が JobSystem より長生きしても制御ブロックを返却できる確保先を使う
        auto *resource = cpu_memory_resource(CpuMemoryUse::Job);
        auto job = std::allocate_shared<JobRecord>(std::pmr::polymorphic_allocator<JobRecord>(resource));
        job->owner = m_state->owner;
        job->routine = std::move(a_routine);
        job->priority = a_priority;
        std::pmr::vector<JobRecord *> pending(resource);
        std::unique_lock lock(m_state->mutex);
        if (m_state->isStopping)
            return submitResult::failure({ErrorCategory::InvalidState, k_submissionStopped});
        if (m_state->outstanding == m_state->desc.maxOutstandingJobs)
            return submitResult::failure({ErrorCategory::InvalidState, "JobSystem.submit.full"});

        // 既存 Job だけを依存元にできるため、Cycle を作らずに登録できる
        pending.reserve(a_dependencies.size());
        for (const auto &handle : a_dependencies)
        {
            auto *parent = handle.m_record.get();
            if (!parent || parent->owner != m_state->owner)
                return submitResult::failure({ErrorCategory::InvalidArgument, "JobSystem.submit.dependency"});
            if (!is_complete(parent->status))
                pending.push_back(parent);
            else if (parent->status != JobStatus::Succeeded)
                job->hasFailedPrerequisite = true;
        }
        std::ranges::sort(pending);
        pending.erase(std::unique(pending.begin(), pending.end()), pending.end());
        for (auto *parent : pending)
        {
            auto &children = *parent->dependents;
            if (children.size() == children.capacity())
                children.reserve(children.size() + children.size() / 2 + 1);
        }
        // 領域確保が成功してから関連先を公開し、途中失敗で不完全な依存を残さない
        job->prerequisites = pending.size();
        auto &queue = pending.empty() ? m_state->ready[priorityIndex] : m_state->blocked;
        queue.push_back(job);
        job->position = std::prev(queue.end());
        for (auto *parent : pending)
            parent->dependents->push_back(job.get());
        ++m_state->outstanding;
        lock.unlock();
        if (pending.empty())
            m_state->waiter.notify_all();
        return submitResult::success(JobHandle(std::move(job)));
    }
    catch (const std::exception &)
    {
        return submitResult::failure({ErrorCategory::PlatformFailure, "JobSystem.submit.exception"});
    }
}

Result<JobStatus> JobSystem::status(const JobHandle &a_job) const
{
    if (!a_job.m_record || a_job.m_record->owner != m_state->owner)
        return Result<JobStatus>::failure({ErrorCategory::InvalidArgument, "JobSystem.status.handle"});
    std::lock_guard lock(m_state->mutex);
    return Result<JobStatus>::success(a_job.m_record->status);
}

Result<void> JobSystem::wait(const JobHandle &a_job)
{
    // Worker を親子の待機だけで占有しないよう、Job 内の依存は submit で登録する
    if (g_isExecutingJob)
        return Result<void>::failure({ErrorCategory::InvalidState, "JobSystem.wait.reentry"});
    if (!a_job.m_record || a_job.m_record->owner != m_state->owner)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "JobSystem.wait.handle"});

    while (true)
    {
        const auto generation = m_state->waiter.generation();
        std::shared_ptr<JobRecord> next;
        {
            std::lock_guard lock(m_state->mutex);
            if (is_complete(a_job.m_record->status))
                return completed_result(*a_job.m_record);
            if (m_state->desc.workerCount == 0 && !m_state->isInlineExecuting)
            {
                // 別 Thread から同時に待機された場合も、呼出側実行は一度に一つだけにする
                next = m_state->take_ready();
                m_state->isInlineExecuting = static_cast<bool>(next);
            }
        }
        if (next)
            m_state->execute(next, true);
        else
            (void)m_state->waiter.wait_for_change(generation, k_waitDuration, {});
    }
}

bool JobSystem::is_executing_job() noexcept
{
    return g_isExecutingJob;
}

Result<void> JobSystem::request_stop()
{
    if (std::this_thread::get_id() != m_owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "JobSystem.request_stop"});
    if (g_isExecutingJob)
        return Result<void>::failure({ErrorCategory::InvalidState, "JobSystem.request_stop.reentry"});

    jobQueue cancelled;
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->isStopping)
            return Result<void>::success();
        m_state->isStopping = true;
        for (auto &queue : m_state->ready)
        {
            cancelled.splice(cancelled.end(), queue);
        }
        cancelled.splice(cancelled.end(), m_state->blocked);
    }
    // Stop Callback と未実行の Capture は任意の処理を持つため、Mutex の外で呼ぶ
    ScopedFlag stopping(g_isExecutingJob);
    m_state->stop.request_stop();
    for (const auto &job : cancelled)
    {
        job->routine = nullptr;
        job->dependents.reset();
    }
    {
        std::lock_guard lock(m_state->mutex);
        m_state->outstanding -= cancelled.size();
        for (const auto &job : cancelled)
            job->status = JobStatus::Cancelled;
    }
    m_state->waiter.notify_all();
    return Result<void>::success();
}

Result<void> JobSystem::shutdown()
{
    if (std::this_thread::get_id() != m_owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "JobSystem.shutdown"});
    if (m_isShuttingDown || g_isExecutingJob)
        return Result<void>::failure({ErrorCategory::InvalidState, "JobSystem.shutdown.reentry"});

    ScopedFlag joining(m_isShuttingDown);
    auto stopped = request_stop();
    if (!stopped.has_value())
        return stopped;

    std::optional<Error> failure;
    for (const auto &worker : m_workers)
    {
        worker->request_stop();
        auto joined = worker->join();
        if (auto *error = joined.try_error(); error && !failure)
            failure.emplace(std::move(*error));
    }
    m_workers.clear();
    // 0 Worker の呼出側実行も、参照する State より先に停止を確認する
    while (true)
    {
        const auto generation = m_state->waiter.generation();
        {
            std::lock_guard lock(m_state->mutex);
            if (!m_state->isInlineExecuting)
                break;
        }
        (void)m_state->waiter.wait_for_change(generation, k_waitDuration, {});
    }
    return failure ? Result<void>::failure(std::move(*failure)) : Result<void>::success();
}

bool JobSystem::is_shutdown_cancellation(const Error &a_error) noexcept
{
    return a_error.category == ErrorCategory::InvalidState &&
           (a_error.operation == k_submissionStopped || a_error.operation == k_cancelledOnStop);
}

std::uint32_t JobSystem::worker_count() const noexcept
{
    return m_state->desc.workerCount;
}
} // namespace cue

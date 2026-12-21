#include "ResourceRequests.h"

#include <algorithm>
#include <atomic>
#include <new>
#include <optional>
#include <utility>

#include <Jobs/JobSystem.h>

namespace cue
{
namespace
{
/// @brief 利用者が取り消した状態を読込の失敗と区別する
[[nodiscard]] Error request_cancelled()
{
    return {ErrorCategory::InvalidState, "ResourceManager.cancelled"};
}

/// @brief 下位 I/O または CPU Job の停止も、型別データの破損と区別する
[[nodiscard]] bool is_load_cancelled(const Error *a_error) noexcept
{
    return a_error && a_error->category == ErrorCategory::InvalidState &&
           (a_error->operation == "AssetPack.cancelled" || a_error->operation == "ResourceManager.cancelled" ||
            JobSystem::is_shutdown_cancellation(*a_error));
}
} // namespace

namespace detail
{
/// @brief Asset ID 一件の読込と、すべての利用者に共有する結果を保持する
struct ResourceRequestRecord final
{
    /// @brief 一件目の利用者と Worker が保持する確保済みの結果領域を用意する
    explicit ResourceRequestRecord(const AssetId &a_id, ResourceRequestPriority a_priority)
        : id(a_id), priority(a_priority)
    {
    }

    /// @brief CPU 資源を公開する。取消後に戻った資源は公開せず、その場で回収する
    void complete(Result<resourceValue> a_result, bool a_isShuttingDown) noexcept
    {
        {
            const std::lock_guard lock(mutex);
            if (a_isShuttingDown || stop.stop_requested() || consumers == 0 || is_load_cancelled(a_result.try_error()))
            {
                status.store(ResourceRequestStatus::Cancelled, std::memory_order_release);
            }
            else
            {
                const auto finished = a_result.has_value() ? ResourceRequestStatus::Ready
                                                            : ResourceRequestStatus::Failed;
                result = std::move(a_result);
                status.store(finished, std::memory_order_release);
            }
        }
        completed.notify_all();
    }

    /// @brief キューから除外した要求に I/O を始めず終了を通知する
    void abort() noexcept
    {
        {
            const std::lock_guard lock(mutex);
            status.store(ResourceRequestStatus::Cancelled, std::memory_order_release);
        }
        stop.request_stop();
        completed.notify_all();
    }

    const AssetId id;
    // Queue の Mutex で保護し、既存の先読みへの通常要求で昇格させる
    ResourceRequestPriority priority;
    std::stop_source stop;
    std::mutex mutex;
    std::condition_variable_any completed;
    std::atomic<ResourceRequestStatus> status = ResourceRequestStatus::Loading;
    std::size_t consumers = 1;
    Result<resourceValue> result =
        Result<resourceValue>::failure({ErrorCategory::PlatformFailure, "ResourceManager.loader_exception"});
};
} // namespace detail

ResourceRequest::ResourceRequest(std::shared_ptr<detail::ResourceRequestRecord> a_record) noexcept
    : m_record(std::move(a_record))
{
}

ResourceRequest::ResourceRequest(ResourceRequest &&) noexcept = default;

ResourceRequest &ResourceRequest::operator=(ResourceRequest &&a_other) noexcept
{
    if (this != &a_other)
    {
        cancel();
        m_record = std::move(a_other.m_record);
    }
    return *this;
}

ResourceRequest::~ResourceRequest()
{
    cancel();
}

ResourceRequestStatus ResourceRequest::status() const noexcept
{
    return m_record ? m_record->status.load(std::memory_order_acquire) : ResourceRequestStatus::Cancelled;
}

Result<std::optional<resourceValue>> ResourceRequest::poll() const
{
    using pollResult = Result<std::optional<resourceValue>>;
    const auto state = status();
    if (state == ResourceRequestStatus::Loading)
    {
        return pollResult::success(std::nullopt);
    }
    if (state == ResourceRequestStatus::Cancelled)
    {
        return pollResult::failure(request_cancelled());
    }
    // status の公開以後、結果は全利用者から不変の値として借用できる
    const auto &result = m_record->result;
    if (const auto *value = result.try_value())
    {
        return pollResult::success(*value);
    }
    return pollResult::failure(*result.try_error());
}

Result<resourceValue> ResourceRequest::wait(std::stop_token a_stop) const
{
    using readResult = Result<resourceValue>;
    if (!m_record || a_stop.stop_requested())
    {
        return readResult::failure(request_cancelled());
    }

    std::unique_lock lock(m_record->mutex);
    const bool finished = m_record->completed.wait(lock, a_stop, [&]
    { return status() != ResourceRequestStatus::Loading; });
    if (!finished || a_stop.stop_requested() || status() == ResourceRequestStatus::Cancelled)
    {
        return readResult::failure(request_cancelled());
    }
    if (const auto *value = m_record->result.try_value())
    {
        return readResult::success(*value);
    }
    return readResult::failure(*m_record->result.try_error());
}

void ResourceRequest::cancel() noexcept
{
    auto record = std::move(m_record);
    if (!record)
    {
        return;
    }
    bool isLastLoading = false;
    {
        const std::lock_guard lock(record->mutex);
        isLastLoading = --record->consumers == 0 &&
                        record->status.load(std::memory_order_relaxed) == ResourceRequestStatus::Loading;
    }
    // Stop Callback は別 Thread の I/O に通知するため、結果を保護する Lock の外で実行する
    if (isLastLoading)
    {
        record->stop.request_stop();
    }
}

Result<void> ResourceManager::AsyncState::run(ResourceManager &a_manager, std::stop_token a_stop)
{
    workerStop = a_stop;
    while (!a_stop.stop_requested())
    {
        std::shared_ptr<detail::ResourceRequestRecord> record;
        {
            std::unique_lock lock(mutex);
            // 読むものがなくなった境界で、所有者がすべて返した ID の参照をまとめて整理する
            if (queue.empty())
                std::erase_if(records, [](const auto &a_entry) { return a_entry.second.expired(); });
            if (!available.wait(lock, a_stop, [&] { return !queue.empty() || !isRunning; }) || !isRunning)
            {
                break;
            }
            const auto demand = std::ranges::find_if(queue, [](const auto &a_record)
            { return a_record->priority == ResourceRequestPriority::Demand; });
            const auto next = demand != queue.end() ? demand : queue.begin();
            record = std::move(*next);
            queue.erase(next);
        }

        execute(a_manager, *record);
    }
    return Result<void>::success();
}

void ResourceManager::AsyncState::execute(ResourceManager &a_manager, detail::ResourceRequestRecord &a_record)
{
    if (a_record.status.load(std::memory_order_acquire) != ResourceRequestStatus::Loading)
    {
        return;
    }
    // Worker の停止と最後の利用者の取消を、共通の I/O Stop Token に集める
    const std::stop_callback stopWorker(workerStop, [&]() noexcept { a_record.stop.request_stop(); });
    if (a_record.stop.stop_requested())
    {
        a_record.abort();
        return;
    }
    try
    {
        a_record.result = a_manager.load_asset(a_record.id, a_record.stop.get_token());
    }
    catch (...)
    {
        // 例外による中断でも、要求の生成時に確保した失敗値を公開する
    }
    std::optional<resourceValue> retained;
    {
        // 停止と結果の公開だけを直列化する。Cache の走査は要求受付と独立して行う
        const std::lock_guard lock(mutex);
        a_record.complete(std::move(a_record.result), !isRunning);
        if (a_record.status.load(std::memory_order_acquire) == ResourceRequestStatus::Ready)
        {
            if (const auto *value = a_record.result.try_value())
            {
                retained.emplace(*value);
            }
        }
    }
    if (retained)
    {
        a_manager.retain_async(a_record.id, *retained);
    }
}

Result<ResourceRequest> ResourceManager::request(const AssetId &a_id, ResourceRequestPriority a_priority)
{
    using requestResult = Result<ResourceRequest>;
    if (!m_async)
    {
        return requestResult::failure({ErrorCategory::InvalidState, "ResourceManager.async_unavailable"});
    }
    switch (a_id.kind())
    {
    case AssetKind::Model:
    case AssetKind::Material:
    case AssetKind::Texture:
    case AssetKind::Scene:
    case AssetKind::Prefab:
    case AssetKind::Effect:
        break;
    default:
        return requestResult::failure({ErrorCategory::InvalidArgument, "ResourceManager.kind:" + a_id.text()});
    }
    return subscribe(a_id, true, a_priority);
}

Result<ResourceRequest> ResourceManager::subscribe(const AssetId &a_id, bool a_isQueued,
                                                   ResourceRequestPriority a_priority)
{
    using requestResult = Result<ResourceRequest>;
    try
    {
        const std::lock_guard lock(m_async->mutex);
        if (!m_async->isRunning)
        {
            return requestResult::failure({ErrorCategory::InvalidState, "ResourceManager.stopped"});
        }
        auto &entry = m_async->records[a_id];
        if (auto current = entry.lock())
        {
            const std::lock_guard recordLock(current->mutex);
            const auto state = current->status.load(std::memory_order_relaxed);
            if (current->consumers != 0 &&
                (state == ResourceRequestStatus::Loading || state == ResourceRequestStatus::Ready))
            {
                // Worker が依存元を先に読む場合、同じ記録を通常 Queue に残して二重実行しない
                if (!a_isQueued && state == ResourceRequestStatus::Loading)
                {
                    std::erase(m_async->queue, current);
                }
                if (a_isQueued && a_priority == ResourceRequestPriority::Demand)
                {
                    current->priority = ResourceRequestPriority::Demand;
                }
                ++current->consumers;
                return requestResult::success(ResourceRequest(std::move(current)));
            }
        }

        // 停止済みの要求は古い Handle に残し、新しい世代を実行できるようにする
        std::shared_ptr<detail::ResourceRequestRecord> displaced;
        if (a_isQueued)
        {
            // 最後の利用者が取り消した未開始の要求を先に回収する
            std::erase_if(m_async->queue, [](const auto &a_pending)
            {
                if (!a_pending->stop.stop_requested())
                {
                    return false;
                }
                a_pending->abort();
                return true;
            });
            if (m_async->queue.size() >= m_async->config.maxQueued)
            {
                if (a_priority == ResourceRequestPriority::Prefetch)
                {
                    return requestResult::failure({ErrorCategory::InvalidState, "ResourceManager.queue_full"});
                }
                const auto speculative = std::ranges::find_if(m_async->queue, [](const auto &a_pending)
                { return a_pending->priority == ResourceRequestPriority::Prefetch; });
                if (speculative == m_async->queue.end())
                {
                    return requestResult::failure({ErrorCategory::InvalidState, "ResourceManager.queue_full"});
                }
                displaced = *speculative;
            }
        }
        auto record = std::make_shared<detail::ResourceRequestRecord>(a_id, a_priority);
        if (a_isQueued)
        {
            // 新しい要求の確保と Queue への追加が失敗しても、既存の先読みを失わない
            m_async->queue.push_back(record);
            if (displaced)
            {
                displaced->abort();
                std::erase(m_async->queue, displaced);
            }
        }
        entry = record;
        if (a_isQueued)
        {
            m_async->available.notify_one();
        }
        return requestResult::success(ResourceRequest(std::move(record)));
    }
    catch (const std::bad_alloc &)
    {
        return requestResult::failure({ErrorCategory::PlatformFailure, "ResourceManager.request.allocation"});
    }
}

Result<resourceValue> ResourceManager::load_dependency(const AssetId &a_id, std::stop_token a_stop)
{
    using loadResult = Result<resourceValue>;
    if (a_stop.stop_requested())
    {
        return loadResult::failure(request_cancelled());
    }
    auto requested = subscribe(a_id, false);
    if (!requested.has_value())
    {
        return loadResult::failure(std::move(*requested.try_error()));
    }
    auto dependency = requested.take_value();
    {
        // 親が待機を終えても、直接の要求元が残っている依存先は最後まで読み込む
        auto record = dependency.m_record;
        const std::stop_callback release(a_stop, [&]() noexcept { dependency.cancel(); });
        m_async->execute(*this, *record);
    }
    return dependency.wait(a_stop);
}

Result<void> ResourceManager::start_async(ThreadFactory &a_factory, ResourceStreamingConfig a_config)
{
    if (m_async)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ResourceManager.start_async.lifecycle"});
    }
    if (a_config.maxQueued == 0)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "ResourceManager.streaming_queue"});
    }
    try
    {
        // Queue は初期状態では空であり、Worker を維持できることを確認してから公開する
        auto state = std::make_unique<AsyncState>(a_config);
        auto started = a_factory.start([this, pending = state.get()](std::stop_token a_stop)
        { return pending->run(*this, a_stop); }, "Cue.AssetLoader");
        if (!started.has_value())
        {
            return Result<void>::failure(std::move(*started.try_error()));
        }
        state->worker = started.take_value();
        set_cache_budget(a_config.maxCachedBytes);
        m_async = std::move(state);
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "ResourceManager.create_allocation"});
    }
}

Result<void> ResourceManager::shutdown()
{
    if (!m_async)
    {
        return Result<void>::success();
    }
    if (m_async->owner != std::this_thread::get_id())
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "ResourceManager.shutdown.owner_thread"});
    }

    {
        const std::lock_guard lock(m_async->mutex);
        if (!m_async->isRunning && !m_async->worker)
        {
            return Result<void>::success();
        }
        m_async->isRunning = false;
        for (const auto &record : m_async->queue)
        {
            record->abort();
        }
        m_async->queue.clear();
        m_async->records.clear();
    }
    m_async->available.notify_all();
    if (!m_async->worker)
    {
        clear_cached();
        return Result<void>::success();
    }

    m_async->worker->request_stop();
    auto joined = m_async->worker->join();
    // Thread の破棄は join の診断失敗時にも借用元より先に Worker を回収する
    m_async->worker.reset();
    if (joined.has_value())
    {
        clear_cached();
    }
    return joined;
}
} // namespace cue

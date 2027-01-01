#include "SceneStreaming.h"

#include <algorithm>
#include <utility>

#include <Profiler/TracyProfiling.h>
#include <Runtime/World.h>

namespace cue
{
void SceneStreaming::trace_pool_work(std::uint64_t a_tick) const noexcept
{
    TracyObjectPoolWork work;
    for (const auto &[ticket, request] : m_requests)
    {
        if (request.pool)
        {
            const auto stats = request.pool->statistics();
            if (!stats.has_value())
            {
                // 回収途中の不完全な合計を使用数 0 として記録しない
                return;
            }
            const auto &value = *stats.try_value();
            ++work.pools;
            work.inUse += value.inUse;
            work.available += value.available;
            work.pending += value.pending;
            work.expansions += value.expansions;
            work.exhaustions += value.exhaustions;
        }
        else if (request.isPrefab && request.instance)
        {
            ++work.instances;
        }
    }
    trace_tracy_pool_work(a_tick, work);
}

Result<std::uint64_t> SceneStreaming::prepare_pool(SceneInstanceHandle a_owner, std::string_view a_id,
                                                  ObjectPoolSettings a_settings)
{
    if (!a_settings.valid() || will_unload(a_owner))
    {
        return Result<std::uint64_t>::failure({ErrorCategory::InvalidArgument, "SceneStreaming.pool_settings"});
    }
    auto submitted = request(a_owner, a_id, AssetKind::Prefab);
    if (const auto *ticket = submitted.try_value())
    {
        m_requests.at(*ticket).poolSettings = a_settings;
    }
    return submitted;
}

Result<EntityHandle> SceneStreaming::acquire_pool(std::uint64_t a_ticket)
{
    using acquired = Result<EntityHandle>;
    const auto found = m_requests.find(a_ticket);
    if (found == m_requests.end() || !found->second.poolSettings)
    {
        return acquired::failure({ErrorCategory::InvalidArgument, "SceneStreaming.pool_ticket"});
    }
    auto &request = found->second;
    if (!request.pool || request.willUnload || will_unload(request.owner))
    {
        return acquired::success({});
    }

    // 既存の枠を公開してから、その実体に属するルートだけを解決する
    auto lease = request.pool->acquire_ready();
    if (!lease.has_value())
    {
        return acquired::failure(*lease.try_error());
    }
    if (!lease.try_value()->instance.world)
    {
        return acquired::success({});
    }
    auto root = request.pool->root(*lease.try_value());
    if (!root.has_value())
    {
        auto released = request.pool->release(*lease.try_value());
        return acquired::failure(released.has_value() ? *root.try_error() : *released.try_error());
    }
    return root;
}

bool SceneStreaming::will_unload(SceneInstanceHandle a_owner) const noexcept
{
    return (m_willUnloadStartup && m_startup == a_owner) ||
           std::ranges::any_of(m_requests, [&](const auto &a_entry)
                               { return a_entry.second.willUnload && a_entry.second.owns(a_owner); });
}

Result<void> SceneStreaming::advance_pools(World &a_world)
{
    // 要求元は先に公開されている。チケットの昇順で子のプールにも破棄予約が伝わる
    for (auto &[ticket, request] : m_requests)
    {
        if (!request.poolSettings || request.willUnload)
        {
            continue;
        }
        auto alive = a_world.is_alive(request.owner);
        if (!alive.has_value())
        {
            return Result<void>::failure(*alive.try_error());
        }
        if (!*alive.try_value() || will_unload(request.owner))
        {
            if (request.pool)
            {
                request.willUnload = true;
            }
            else
            {
                finish(request, CUE_SCRIPT_ASSET_CANCELLED);
            }
            continue;
        }
        if (request.pool)
        {
            auto collected = request.pool->collect_returns();
            if (!collected.has_value())
            {
                return collected;
            }
            auto grown = request.pool->replenish();
            if (!grown.has_value())
            {
                // 予算不足など、増設した分だけを巻き戻せた場合は既存の貸出を継続する
                if (grown.try_error()->category == ErrorCategory::Fatal || !request.pool->statistics().has_value())
                {
                    return grown;
                }
                request.error = std::move(*grown.try_error());
            }
            else if (request.error)
            {
                auto stats = request.pool->statistics();
                if (!stats.has_value())
                {
                    return Result<void>::failure(*stats.try_error());
                }
                if (stats.try_value()->available)
                {
                    request.error.reset();
                }
            }
        }
    }
    return Result<void>::success();
}
} // namespace cue

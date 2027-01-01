#include <GameRuntime/GameSession.h>

#include <algorithm>
#include <limits>
#include <new>
#include <utility>
#include <vector>

#include <Assets/EffectAsset.h>
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/World.h>

#include "SceneStreaming.h"

namespace cue
{
namespace
{
using effectNotifications = std::pmr::vector<std::pair<EntityHandle, EffectEvent>>;

/// @brief 無効な親以下の Loop を除外する。GPU の衝突時刻は不明なので子イベントは最長寿命を使う
[[nodiscard]] double playback_end(std::span<const EffectEmitterDesc> a_nodes)
{
    const auto windows = effect_event_windows(a_nodes);
    float end = 0;
    for (std::size_t i = 0; i < a_nodes.size(); ++i)
    {
        const auto &node = a_nodes[i];
        if (node.node.kind == EffectNodeKind::Group ||
            !effect_local_time(a_nodes, i, (std::numeric_limits<double>::max)()))
        {
            continue;
        }
        if (node.playback.isLooping)
        {
            return std::numeric_limits<double>::infinity();
        }
        end = (std::max)(end, windows[i]);
        if (!node.advanced.eventSource)
        {
            end = (std::max)(end, effect_parent_delay(a_nodes, node) + effect_track_end(node));
        }
    }
    return end;
}

/// @brief Script からの再生操作は次の配送に残し、同じ通知を再帰的に実行しない
[[nodiscard]] Result<void> notify(World &a_world, ScriptSystem &a_scripts, const effectNotifications &a_events)
{
    for (const auto &[entity, reason] : a_events)
    {
        auto alive = a_world.is_alive(entity);
        if (!alive.has_value())
        {
            return Result<void>::failure(*alive.try_error());
        }
        if (*alive.try_value())
        {
            auto sent = a_scripts.dispatch_effect_event(a_world, entity, reason);
            if (!sent.has_value())
            {
                return sent;
            }
        }
    }
    return Result<void>::success();
}
} // namespace

Result<bool> SceneStreaming::change_effect(EntityHandle a_target, SceneInstanceHandle a_owner, std::string_view a_id)
{
    auto entry = std::ranges::find(m_effectChanges, a_target, &EffectChange::target);
    const bool cancelled = entry != m_effectChanges.end() && entry->pending.has_value();
    if (a_id.empty())
    {
        if (cancelled)
        {
            entry->pending.reset();
        }
        return Result<bool>::success(cancelled);
    }
    auto id = AssetId::parse(a_id, AssetKind::Effect);
    if (!id.has_value())
    {
        return Result<bool>::failure(*id.try_error());
    }
    auto request = m_assets.request(*id.try_value());
    if (!request.has_value())
    {
        return Result<bool>::failure(*request.try_error());
    }
    // 代替要求を確保してから旧要求を返す。同一 Asset なら I/O の購読が途切れない
    if (entry == m_effectChanges.end())
    {
        try
        {
            m_effectChanges.push_back({a_target, a_owner, request.take_value(), {}});
        }
        catch (const std::bad_alloc &)
        {
            return Result<bool>::failure({ErrorCategory::PlatformFailure, "SceneStreaming.effect_budget"});
        }
    }
    else
    {
        entry->pending.emplace(request.take_value());
    }
    return Result<bool>::success(cancelled);
}

Result<void> SceneStreaming::advance_effect_changes(World &a_world, const ScriptSystem &a_scripts)
{
    bool retired = false;
    for (auto &change : m_effectChanges)
    {
        auto alive = a_world.is_alive(change.target);
        if (!alive.has_value())
        {
            return Result<void>::failure(*alive.try_error());
        }
        if (!*alive.try_value())
        {
            retired |= change.active != nullptr;
            change.pending.reset();
            change.active.reset();
            continue;
        }
        if (!change.pending)
        {
            continue;
        }
        auto loaded = change.pending->poll();
        if (loaded.has_value() && !*loaded.try_value())
        {
            continue;
        }
        auto component = a_world.get_component<EffectComponent>(change.target);
        if (!component.has_value())
        {
            change.pending.reset();
            retired |= change.active != nullptr;
            change.active.reset();
            continue;
        }
        auto &effect = **component.try_value();
        const auto *next = loaded.has_value() ?
            std::get_if<std::shared_ptr<const EffectResource>>(&**loaded.try_value()) : nullptr;
        if (!next || !*next || std::ranges::any_of((*next)->textures, [](const auto &a_texture)
            { return !a_texture || a_texture->data.isCube; }))
        {
            a_scripts.warn(loaded.has_value() ? "Effect.replace.invalid_resource" : loaded.try_error()->operation);
            change.pending.reset();
            effect.pendingEvents.push_back(EffectEvent::Failed);
            continue;
        }
        // 同じ所有スレッドで候補だけを仮置きし、描画側の受理後に Component を確定する
        auto id = (*next)->asset.assetId;
        effect.pendingEvents.reserve(effect.pendingEvents.size() + 1);
        auto previous = std::exchange(change.active, *next);
        auto published = publish();
        if (!published.has_value())
        {
            change.active = std::move(previous);
            if (published.try_error()->operation == "SceneStreaming.render_busy")
            {
                continue;
            }
            a_scripts.warn(published.try_error()->operation);
            change.pending.reset();
            effect.pendingEvents.push_back(EffectEvent::Failed);
            continue;
        }
        change.pending.reset();
        effect.effectAssetId = std::move(id);
        effect.ageSeconds = 0;
        effect.endSeconds = -1;
        effect.hasPendingStart = true;
        effect.isPaused = false;
        effect.playOnStart = true;
        ++effect.playbackRevision;
        effect.parameters.clear();
        effect.pendingEvents.push_back(EffectEvent::Replaced);
    }
    std::erase_if(m_effectChanges, [](const auto &a_change) { return !a_change.pending && !a_change.active; });
    if (retired)
    {
        auto published = publish(nullptr, true);
        if (!published.has_value())
        {
            if (published.try_error()->operation != "SceneStreaming.render_busy")
            {
                return published;
            }
            // 描画世代を更新中なら、Visual と同じ回収経路で次の更新にも再試行する
            m_retireVisuals = true;
        }
    }
    return Result<void>::success();
}

Result<void> SceneStreaming::end_effects(World &a_world, ScriptSystem &a_scripts, std::optional<SceneInstanceHandle> a_owner)
{
    effectNotifications notifications{cpu_memory_resource(CpuMemoryUse::Frame)};
    auto queued = a_world.for_each<EffectComponent>([&](EntityHandle a_entity, EffectComponent &a_effect)
    {
        if (a_owner)
        {
            auto owner = a_world.scene_instance(a_entity);
            if (!owner.has_value() || *owner.try_value() != *a_owner)
            {
                return Result<void>::success();
            }
        }
        for (auto reason : a_effect.pendingEvents)
        {
            notifications.emplace_back(a_entity, reason);
        }
        a_effect.pendingEvents.clear();
        if (a_effect.playOnStart && !a_effect.effectAssetId.empty())
        {
            a_effect.playOnStart = false;
            notifications.emplace_back(a_entity, EffectEvent::SceneDestroyed);
        }
        return Result<void>::success();
    });
    if (!queued.has_value())
    {
        return queued;
    }
    return notify(a_world, a_scripts, notifications);
}

Result<void> GameSession::advance_effects(double a_seconds)
{
    effectNotifications notifications{cpu_memory_resource(CpuMemoryUse::Frame)};
    auto queued = m_world->for_each<EffectComponent>([&](EntityHandle a_entity, EffectComponent &a_effect)
    {
        for (auto reason : a_effect.pendingEvents)
        {
            notifications.emplace_back(a_entity, reason);
        }
        a_effect.pendingEvents.clear();
        if (!a_effect.playOnStart || a_effect.isPaused || a_effect.speed <= 0.0f)
        {
            return Result<void>::success();
        }
        const double before = a_effect.hasPendingStart ? -1.0 : a_effect.ageSeconds;
        a_effect.ageSeconds += a_seconds * a_effect.speed;
        a_effect.hasPendingStart = false;
        if (!m_scenes || a_effect.effectAssetId.empty())
        {
            return Result<void>::success();
        }
        if (a_effect.endSeconds < 0)
        {
            auto nodes = m_scenes->effect_nodes(a_effect.effectAssetId);
            if (!nodes.has_value())
            {
                return Result<void>::failure(*nodes.try_error());
            }
            a_effect.endSeconds = playback_end(*nodes.try_value());
        }
        // Snapshot の複数回取得で同じ音が重ならないよう、更新境界でだけ再生要求を発行する
        if (m_audio && m_audio->has_output() && a_effect.ageSeconds > before)
        {
            auto audio = trigger_effect_audio(a_entity, a_effect.effectAssetId, before, a_effect.ageSeconds);
            if (!audio.has_value())
            {
                return audio;
            }
        }
        if (a_effect.ageSeconds >= a_effect.endSeconds)
        {
            a_effect.playOnStart = false;
            notifications.emplace_back(a_entity, EffectEvent::Completed);
        }
        return Result<void>::success();
    });
    if (!queued.has_value())
    {
        return queued;
    }
    if (notifications.empty())
    {
        return Result<void>::success();
    }
    auto delivered = notify(*m_world, *m_scripts, notifications);
    if (!delivered.has_value())
    {
        return delivered;
    }
    // 通常の World 更新末尾より後に Script が位置を書き換えた場合も、同じ Tick の描画へ反映する
    return m_world->refresh_world_transforms();
}
} // namespace cue

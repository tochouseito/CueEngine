#include "TimelinePlayback.h"

#include <algorithm>
#include <charconv>
#include <new>
#include <utility>

#include <Audio/AudioSystem.h>
#include <Math/Quaternion.h>
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <ScriptRuntime/ScriptSystem.h>

#include "SceneStreaming.h"

namespace cue
{
namespace
{
/// @brief 通知先の Script は Callback 中だけ文字列を借用する
CueScriptString borrow(const std::string &a_text)
{
    return {a_text.data(), static_cast<std::uint32_t>(a_text.size())};
}

/// @brief 非同期要求が終わるまで元の境界位置を保持する。距離マーカーの差分ではなく解決後の値を記録する
std::string describe(const SceneTimeline &a_timeline, const TimelineTrack &a_track, const TimelineEvent &a_event,
                     double a_position)
{
    char buffer[64];
    const auto last = std::to_chars(buffer, buffer + sizeof(buffer), a_position).ptr;
    return " / timeline=" + a_timeline.id + " / track=" + a_track.id + " / event=" + a_event.id +
           " / position=" + std::string(buffer, last) + (a_timeline.clock == TimelineClock::Seconds ? "s" : "m") +
           " / target=" + a_track.targetId + " / asset=" + a_event.assetId;
}

/// @brief 編隊内の相対配置を保つため各ルートの姿勢を出現点からの相対値として扱う
Result<void> place_formation(World &a_world, SceneInstanceHandle a_spawned, EntityHandle a_target)
{
    if (!a_target.world)
    {
        return Result<void>::success();
    }
    const auto origin = a_world.current_world_pose(a_target);
    if (!origin.has_value())
    {
        return Result<void>::failure(*origin.try_error());
    }
    auto entities = a_world.entities(a_spawned);
    if (!entities.has_value())
    {
        return Result<void>::failure(*entities.try_error());
    }
    for (const auto entity : *entities.try_value())
    {
        auto parent = a_world.parent(entity);
        if (!parent.has_value())
        {
            return Result<void>::failure(*parent.try_error());
        }
        if (*parent.try_value())
        {
            continue;
        }
        auto transform = a_world.get_component<TransformComponent>(entity);
        if (!transform.has_value())
        {
            return Result<void>::failure(*transform.try_error());
        }
        auto local = (*transform.try_value())->local();
        auto offset = math::rotate(origin.try_value()->rotation, local.position);
        if (!offset.has_value())
        {
            return Result<void>::failure(*offset.try_error());
        }
        local.position = origin.try_value()->position + *offset.try_value();
        local.rotation = origin.try_value()->rotation * local.rotation;
        auto moved = (*transform.try_value())->set_local(local);
        if (!moved.has_value())
        {
            return moved;
        }
    }
    return Result<void>::success();
}
} // namespace

TimelinePlayback::TimelinePlayback(World &a_world, ScriptSystem &a_scripts, SceneStreaming *a_scenes,
                                   IAudioSystem *a_audio)
    : m_world(a_world), m_scripts(a_scripts), m_scenes(a_scenes), m_audio(a_audio)
{
}

Result<void> TimelinePlayback::request_spawn(Instance &a_instance, const TimelineEvent &a_event)
{
    if (!m_scenes || m_scenes->will_unload(a_instance.owner))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Timeline.prefab.unavailable"});
    }
    const auto capacity = a_event.poolCapacity;
    if (capacity)
    {
        a_instance.pooled = true;
        const auto found = std::ranges::find_if(m_pools,
                                                [&](const Pool &a_pool)
                                                {
                                                    return a_pool.owner == a_instance.owner &&
                                                           a_pool.asset == a_event.assetId &&
                                                           a_pool.capacity == capacity;
                                                });
        if (found != m_pools.end())
        {
            a_instance.ticket = found->ticket;
            return publish_spawn(a_instance);
        }
        auto prepared = m_scenes->prepare_pool(a_instance.owner, a_event.assetId, {capacity, 0, capacity});
        if (!prepared.has_value())
        {
            return Result<void>::failure(*prepared.try_error());
        }
        a_instance.ticket = prepared.take_value();
        m_pools.push_back({a_instance.owner, a_event.assetId, capacity, a_instance.ticket});
    }
    else
    {
        auto ticket = m_scenes->request(a_instance.owner, a_event.assetId, AssetKind::Prefab);
        if (!ticket.has_value())
        {
            return Result<void>::failure(*ticket.try_error());
        }
        a_instance.ticket = ticket.take_value();
        m_scenes->m_requests.at(a_instance.ticket).isTimelineSpawn = true;
    }
    return Result<void>::success();
}

Result<void> TimelinePlayback::publish_spawn(Instance &a_instance)
{
    const auto status = m_scenes->status(a_instance.ticket);
    if (!status.has_value())
    {
        return Result<void>::failure(*status.try_error());
    }
    if (*status.try_value() == CUE_SCRIPT_ASSET_LOADING)
    {
        return Result<void>::success();
    }
    if (*status.try_value() != CUE_SCRIPT_ASSET_READY)
    {
        auto request = m_scenes->instance(a_instance.ticket);
        return Result<void>::failure(request.has_value()
                                         ? Error{ErrorCategory::InvalidState, "Timeline.prefab.cancelled"}
                                         : *request.try_error());
    }
    if (a_instance.pooled)
    {
        // 同じ Tick に区間が終了して次が始まる場合、返却中の枠は次の公開境界まで再利用できない
        const auto &pool = m_scenes->m_requests.at(a_instance.ticket).pool;
        if (pool)
        {
            const auto stats = pool->statistics();
            if (!stats.has_value())
            {
                return Result<void>::failure(*stats.try_error());
            }
            if (!stats.try_value()->available && stats.try_value()->pending)
            {
                return Result<void>::success();
            }
        }
        const auto acquired = m_scenes->acquire_pool(a_instance.ticket);
        if (!acquired.has_value())
        {
            return Result<void>::failure(*acquired.try_error());
        }
        if (!acquired.try_value()->world)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Timeline.pool.exhausted"});
        }
        auto instance = m_world.scene_instance(*acquired.try_value());
        if (!instance.has_value())
        {
            return Result<void>::failure(*instance.try_error());
        }
        a_instance.spawned = instance.take_value();
    }
    else
    {
        auto instance = m_scenes->instance(a_instance.ticket);
        if (!instance.has_value())
        {
            return Result<void>::failure(*instance.try_error());
        }
        a_instance.spawned = instance.take_value();
    }
    return place_formation(m_world, a_instance.spawned, a_instance.target);
}

Result<void> TimelinePlayback::start_effect(Instance &a_instance, const TimelineEvent &a_event)
{
    if (!m_scenes)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Timeline.effect.unavailable"});
    }
    auto nodes = m_scenes->effect_nodes(a_event.assetId);
    if (!nodes.has_value())
    {
        return Result<void>::failure(*nodes.try_error());
    }
    // 専用の子 Entity を用意し、対象に既に付いている Effect には触れない
    auto entity = m_world.create_entity(a_instance.owner, "Timeline." + a_event.id, "Timeline." + a_event.id);
    if (!entity.has_value())
    {
        return Result<void>::failure(*entity.try_error());
    }
    a_instance.effect = entity.take_value();
    auto transform = m_world.add_component<TransformComponent>(a_instance.effect);
    if (!transform.has_value())
    {
        return Result<void>::failure(*transform.try_error());
    }
    auto effect = m_world.add_component<EffectComponent>(a_instance.effect);
    if (!effect.has_value())
    {
        return Result<void>::failure(*effect.try_error());
    }
    (*effect.try_value())->effectAssetId = a_event.assetId;
    a_instance.audio = std::stop_source{};
    return a_instance.target.world ? m_world.set_parent(a_instance.effect, a_instance.target) : Result<void>::success();
}

Result<void> TimelinePlayback::start(Instance &a_instance, const TimelineEvent &a_event, bool a_restore)
{
    switch (a_event.kind)
    {
    case TimelineEventKind::SpawnPrefab:
        return request_spawn(a_instance, a_event);
    case TimelineEventKind::Effect:
        return start_effect(a_instance, a_event);
    case TimelineEventKind::Audio:
        if (!m_audio || !m_audio->has_output())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Timeline.audio.unavailable"});
        }
        a_instance.audio = std::stop_source{};
        return m_audio->play_owned(a_event.assetId, a_event.isBgm ? AudioBus::Bgm : AudioBus::Sfx, a_event.loopAudio,
                                   a_event.gain, a_instance.audio.get_token(), a_instance.location);
    case TimelineEventKind::Camera:
    {
        auto camera = m_world.push_camera_override(a_instance.target, a_restore ? 0 : a_event.blendSeconds);
        if (!camera.has_value())
        {
            return Result<void>::failure(*camera.try_error());
        }
        a_instance.camera = camera.take_value();
        if (a_event.shakeAmplitude > 0 && !a_restore)
        {
            CameraShakeSettings shake;
            shake.translation = {a_event.shakeAmplitude, a_event.shakeAmplitude, 0};
            shake.durationSeconds = a_event.shakeSeconds;
            shake.frequencyHz = a_event.shakeHz;
            auto played = m_world.play_camera_shake(shake);
            if (!played.has_value())
            {
                return Result<void>::failure(*played.try_error());
            }
        }
        return Result<void>::success();
    }
    default:
        return Result<void>::success();
    }
}

void TimelinePlayback::release(Instance &a_instance)
{
    const auto check = [&](const auto &a_result)
    {
        if (!a_result.has_value())
        {
            m_scripts.warn(a_result.try_error()->operation + a_instance.location);
        }
    };
    a_instance.audio.request_stop();
    if (a_instance.camera)
    {
        check(m_world.release_camera_override(a_instance.camera));
    }
    if (a_instance.effect.world)
    {
        auto alive = m_world.is_alive(a_instance.effect);
        if (alive.has_value() && *alive.try_value())
        {
            check(m_world.destroy_entity(a_instance.effect));
        }
    }
    if (!a_instance.ticket)
    {
        return;
    }
    auto found = m_scenes->m_requests.find(a_instance.ticket);
    if (found == m_scenes->m_requests.end() || found->second.willUnload)
    {
        return;
    }
    auto &request = found->second;
    if (a_instance.pooled)
    {
        if (request.pool && a_instance.spawned.world)
        {
            // スクリプトによる早期返却後、同じ枠の新しい貸出を巻き込まない
            if (const auto lease = request.pool->current_lease(a_instance.spawned))
            {
                check(request.pool->release(*lease));
            }
        }
    }
    else if (request.instance)
    {
        // 描画資源を次の公開境界で返せるまで、旧個体の描画と更新を止める
        auto entities = m_world.entities(*request.instance);
        if (entities.has_value())
        {
            for (auto entity : *entities.try_value())
            {
                check(m_world.set_active(entity, false));
            }
        }
        check(m_scenes->unload(*request.instance));
    }
    else if (request.status == CUE_SCRIPT_ASSET_LOADING)
    {
        check(m_scenes->cancel(a_instance.ticket));
    }
}

bool TimelinePlayback::play_effect_audio(EntityHandle a_entity, std::string_view a_id, float a_gain)
{
    const auto found = std::ranges::find(m_instances, a_entity, &Instance::effect);
    if (found == m_instances.end() || !m_audio)
    {
        return false;
    }
    const auto played =
        m_audio->play_owned(a_id, AudioBus::Sfx, false, a_gain, found->audio.get_token(), found->location);
    if (!played.has_value() && !found->warnedAudio)
    {
        m_scripts.warn(played.try_error()->operation + found->location + " / clip=" + std::string(a_id));
        found->warnedAudio = true;
    }
    return true;
}

bool TimelinePlayback::target_expired(const Instance &a_instance) const
{
    if (!a_instance.target.world)
    {
        return false;
    }
    const auto active = m_world.is_active(a_instance.target);
    if (active.has_value() && *active.try_value())
    {
        return false;
    }
    m_scripts.warn("Timeline.target.expired" + a_instance.location);
    return true;
}

void TimelinePlayback::shutdown()
{
    for (auto &item : m_instances)
    {
        release(item);
    }
    m_instances.clear();
    retire_unused_pools();
}

void TimelinePlayback::retire_unused_pools()
{
    // 全イベントの確定後に調べ、同じ Tick に別の区間が引き継いだチケットは保持する
    std::erase_if(m_pools,
                  [&](const Pool &a_pool)
                  {
                      if (std::ranges::find(m_instances, a_pool.ticket, &Instance::ticket) != m_instances.end())
                      {
                          return false;
                      }
                      const auto cancelled = m_scenes->cancel(a_pool.ticket);
                      if (!cancelled.has_value())
                      {
                          m_scripts.warn(cancelled.try_error()->operation + " / asset=" + a_pool.asset);
                      }
                      return true;
                  });
}

Result<void> TimelinePlayback::prepare(SceneInstanceHandle a_startup, const GameTimelines *a_initial)
{
    try
    {
        std::erase_if(m_pools,
                      [&](const Pool &a_pool)
                      {
                          const auto status = m_scenes->status(a_pool.ticket);
                          return !status.has_value() || (*status.try_value() != CUE_SCRIPT_ASSET_READY &&
                                                         *status.try_value() != CUE_SCRIPT_ASSET_LOADING);
                      });
        const auto previousSize = m_instances.size();
        for (auto it = m_instances.begin(); it != m_instances.end();)
        {
            auto &item = *it;
            const auto alive = m_world.is_alive(item.owner);
            if (!alive.has_value())
            {
                return Result<void>::failure(*alive.try_error());
            }
            bool retire = !*alive.try_value() || target_expired(item);
            if (!retire && item.ticket)
            {
                if (item.spawned.world)
                {
                    const auto valid = m_world.is_alive(item.spawned);
                    retire = !valid.has_value() || !*valid.try_value();
                }
                else
                {
                    // 読込完了と同じ更新で区間を抜ける場合、表示されない敵の Start を一度も呼ばない
                    const auto *timelines = item.owner == a_startup ? a_initial : m_scenes->timelines(item.owner);
                    if (!timelines || timelines->supersedes(item.timelineId, item.eventId))
                    {
                        m_scripts.warn("Timeline.prefab.not_ready" + item.location);
                        retire = true;
                    }
                    else
                    {
                        auto ready = publish_spawn(item);
                        if (!ready.has_value())
                        {
                            m_scripts.warn(ready.try_error()->operation + item.location);
                            retire = true;
                        }
                    }
                }
            }
            if (!retire && item.effect.world)
            {
                auto effect = m_world.get_component<const EffectComponent>(item.effect);
                retire = !effect.has_value() || !(*effect.try_value())->playOnStart;
            }
            if (retire)
            {
                release(item);
                it = m_instances.erase(it);
            }
            else
            {
                ++it;
            }
        }
        if (previousSize != m_instances.size())
        {
            retire_unused_pools();
        }
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Timeline.prepare.allocation"});
    }
}

Result<void> TimelinePlayback::apply(const TimelineCommand &a_command)
{
    const auto &timeline = *a_command.timeline;
    const auto *change = a_command.change ? &*a_command.change : nullptr;
    const auto *track = change ? &timeline.tracks[change->track] : nullptr;
    const auto *event = change ? &track->events[change->event] : nullptr;
    // 同じイベントは周回しても一つだけ所有し、再発火では前回の未完了要求も取り消す
    if (!event || event->kind != TimelineEventKind::Signal)
    {
        std::erase_if(m_instances,
                      [&](Instance &a_item)
                      {
                          if (a_item.owner != a_command.owner || a_item.timelineId != timeline.id ||
                              (event && a_item.eventId != event->id))
                          {
                              return false;
                          }
                          release(a_item);
                          return true;
                      });
    }
    if (!change)
    {
        return Result<void>::success();
    }
    const auto action = change->action;
    const bool restore = action == TimelineAction::Restore;
    // シークと逆進はカメラ位置だけを復元し、通過した敵の生成や発音をやり直さない
    if (action != TimelineAction::Leave)
    {
        EntityHandle target{};
        if (!track->targetId.empty())
        {
            auto found = m_world.find_by_id(a_command.owner, track->targetId);
            if (found.has_value())
            {
                target = found.take_value();
            }
            auto active = m_world.is_active(target);
            if (!active.has_value() || !*active.try_value())
            {
                m_scripts.warn("Timeline.target.unavailable" + describe(timeline, *track, *event, change->position));
                return Result<void>::success();
            }
        }
        if (event->kind != TimelineEventKind::Signal && (!restore || event->kind == TimelineEventKind::Camera))
        {
            auto &item = m_instances.emplace_back();
            item.owner = a_command.owner;
            item.timelineId = timeline.id;
            item.eventId = event->id;
            item.location = describe(timeline, *track, *event, change->position);
            item.target = target;
            auto started = start(item, *event, restore);
            if (!started.has_value())
            {
                m_scripts.warn(started.try_error()->operation + item.location);
                release(item);
                m_instances.pop_back();
                if (started.try_error()->category == ErrorCategory::Fatal)
                {
                    return started;
                }
            }
        }
    }
    // 通知は境界の通過を表す。非同期の出現完了や音声出力の成功を意味しない
    const CueScriptTimelineEvent notice{borrow(timeline.id),
                                        borrow(event->id),
                                        borrow(track->id),
                                        borrow(track->targetId),
                                        borrow(event->name),
                                        change->position,
                                        static_cast<std::int32_t>(action),
                                        static_cast<std::int32_t>(event->kind)};
    return m_scripts.dispatch_timeline_event(m_world, a_command.owner, notice);
}

Result<void> TimelinePlayback::dispatch(SceneInstanceHandle a_startup, GameTimelines *a_initial)
{
    try
    {
        m_batch.clear();
        if (a_initial)
        {
            a_initial->collect(a_startup, m_batch);
        }
        if (m_scenes)
        {
            m_scenes->collect_timelines(m_batch);
        }
        for (const auto &command : m_batch)
        {
            auto applied = apply(command);
            if (!applied.has_value())
            {
                return applied;
            }
        }
        const auto retired = std::erase_if(m_instances,
                                           [&](Instance &a_item)
                                           {
                                               if (!target_expired(a_item))
                                               {
                                                   return false;
                                               }
                                               release(a_item);
                                               return true;
                                           });
        if (m_batch.empty() && !retired)
        {
            return Result<void>::success();
        }
        m_batch.clear();
        retire_unused_pools();
        return m_world.refresh_world_transforms();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Timeline.dispatch.allocation"});
    }
}
} // namespace cue

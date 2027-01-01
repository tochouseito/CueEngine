#include "GameTimelines.h"

#include <algorithm>
#include <new>
#include <utility>

#include <Scene/Scene.h>

#include "SceneStreaming.h"

namespace cue
{
Result<void> GameTimelines::initialize(const Scene &a_scene)
{
    std::vector<TimelinePlayer> players;
    const auto &descriptor = a_scene.descriptor();
    players.reserve(descriptor.timelines.size());
    for (const auto &definition : descriptor.timelines)
    {
        const SplineMotion *motion = nullptr;
        if (definition.clock == TimelineClock::Distance)
        {
            const auto path =
                std::ranges::find(descriptor.objects, definition.splineId, &SceneObjectDescriptor::objectId);
            if (path == descriptor.objects.end() || !path->spline)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Timeline.spline:" + definition.id});
            }
            motion = &path->spline->motion;
        }
        auto player = TimelinePlayer::create(definition, motion);
        if (!player.has_value())
        {
            return Result<void>::failure(*player.try_error());
        }
        players.push_back(player.take_value());
    }
    m_commands.clear();
    m_players = std::move(players);
    return Result<void>::success();
}

Result<void> GameTimelines::record(const TimelinePlayer &a_player, bool a_cancel)
{
    const auto before = m_commands.size();
    try
    {
        if (a_cancel)
        {
            m_commands.push_back({&a_player.definition(), std::nullopt});
        }
        for (const auto &change : a_player.changes())
        {
            m_commands.push_back({&a_player.definition(), change});
        }
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        m_commands.resize(before);
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Timeline.command.allocation"});
    }
}

bool GameTimelines::supersedes(std::string_view a_timeline, std::string_view a_event) const noexcept
{
    return std::ranges::any_of(
        m_commands,
        [&](const TimelineCommand &a_command)
        {
            const auto &change = a_command.change;
            return a_command.timeline->id == a_timeline &&
                   (!change || a_command.timeline->tracks[change->track].events[change->event].id == a_event);
        });
}

void GameTimelines::collect(SceneInstanceHandle a_owner, std::vector<TimelineCommand> &a_output)
{
    for (auto &command : m_commands)
    {
        command.owner = a_owner;
        a_output.push_back(command);
    }
    m_commands.clear();
}

Result<void> GameTimelines::advance(double a_seconds)
{
    for (auto &player : m_players)
    {
        auto advanced = player.advance(player.definition().clock == TimelineClock::Seconds ? a_seconds : 0);
        if (!advanced.has_value())
        {
            auto error = *advanced.try_error();
            error.operation += ":" + player.definition().id;
            return Result<void>::failure(std::move(error));
        }
        auto recorded = record(player, false);
        if (!recorded.has_value())
        {
            return recorded;
        }
    }
    return Result<void>::success();
}

Result<CueScriptTimelineInfo> GameTimelines::control(std::string_view a_id, std::uint32_t a_operation, double a_value,
                                                     bool a_loop)
{
    using result = Result<CueScriptTimelineInfo>;
    const auto found =
        std::ranges::find_if(m_players, [a_id](const auto &a_player) { return a_player.definition().id == a_id; });
    if (found == m_players.end())
    {
        return result::failure({ErrorCategory::InvalidArgument, "Timeline.id:" + std::string(a_id)});
    }
    auto &player = *found;
    const bool restarting = a_operation == CUE_TIMELINE_PLAY && player.state() == TimelineState::Finished;
    const bool distance = player.definition().clock == TimelineClock::Distance;
    auto applied = Result<void>::success();
    switch (a_operation)
    {
    case CUE_TIMELINE_INFO:
        break;
    case CUE_TIMELINE_PLAY:
        applied = player.play(a_loop, a_value);
        break;
    case CUE_TIMELINE_PAUSE:
        player.pause();
        break;
    case CUE_TIMELINE_RESUME:
        player.resume();
        break;
    case CUE_TIMELINE_STOP:
        player.stop();
        break;
    case CUE_TIMELINE_SEEK:
        applied = player.seek(a_value);
        break;
    case CUE_TIMELINE_SPEED:
        applied = player.set_speed(a_value);
        break;
    case CUE_TIMELINE_DISTANCE:
        if (!distance)
        {
            return result::failure({ErrorCategory::InvalidArgument, "Timeline.distance_clock"});
        }
        applied = player.advance(a_value);
        break;
    default:
        return result::failure({ErrorCategory::InvalidArgument, "Timeline.operation"});
    }
    if (!applied.has_value())
    {
        return result::failure(*applied.try_error());
    }
    // 情報照会では最後の境界を再利用するが、演出や通知は二重に発行しない
    if (a_operation != CUE_TIMELINE_INFO)
    {
        auto recorded =
            record(player, restarting || a_operation == CUE_TIMELINE_STOP || a_operation == CUE_TIMELINE_SEEK);
        if (!recorded.has_value())
        {
            return result::failure(*recorded.try_error());
        }
    }
    const auto triggers = std::ranges::count(player.changes(), TimelineAction::Trigger, &TimelineChange::action);
    return result::success({player.position(), player.definition().length, player.speed(),
                            player.state() == TimelineState::Playing, player.state() == TimelineState::Paused,
                            player.state() == TimelineState::Finished, player.loop(), distance,
                            static_cast<std::int32_t>(triggers), static_cast<std::int32_t>(player.active_count())});
}

GameTimelines *SceneStreaming::timelines(SceneInstanceHandle a_owner) noexcept
{
    for (auto &[ticket, request] : m_requests)
    {
        // 破棄を予約した Tick や描画資源の公開待ちでも、旧 Scene の Script はまだ動いている
        if (request.instance == a_owner && !request.isPrefab)
        {
            return &request.timelines;
        }
    }
    return nullptr;
}

void SceneStreaming::collect_timelines(std::vector<TimelineCommand> &a_output)
{
    for (auto &[ticket, request] : m_requests)
    {
        if (request.instance && !request.isPrefab)
        {
            request.timelines.collect(*request.instance, a_output);
        }
    }
}

Result<void> SceneStreaming::advance_timelines(double a_seconds)
{
    for (auto &[ticket, request] : m_requests)
    {
        if (request.instance && !request.isPrefab)
        {
            auto advanced = request.timelines.advance(a_seconds);
            if (!advanced.has_value())
            {
                return advanced;
            }
        }
    }
    return Result<void>::success();
}
} // namespace cue

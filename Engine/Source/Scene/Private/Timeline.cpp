#include "TimelineFormat.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>
#include <Scene/Scene.h>

namespace cue
{
namespace
{
constexpr std::array<std::string_view, 5> k_eventKinds{"signal", "prefab", "camera", "audio", "effect"};

/// @brief 空の参照欄も列として残す。種別ごとの末尾設定を受け取る場合だけ追加列を許可する
template <std::size_t N>
bool split_fields(std::string_view a_value, std::array<std::string_view, N> &a_fields,
                  std::string_view *a_settings = nullptr)
{
    for (std::size_t index = 0; index < N; ++index)
    {
        const auto separator = a_value.find('|');
        a_fields[index] = a_value.substr(0, separator);
        if (separator == std::string_view::npos)
        {
            return index + 1 == N;
        }
        a_value.remove_prefix(separator + 1);
    }
    if (!a_settings || a_value.empty())
    {
        return false;
    }
    *a_settings = a_value;
    return true;
}

/// @brief 名前に日本語と空白を許可し、行の構造を壊す文字と前後の空白を除く
bool valid_label(std::string_view a_name)
{
    return !a_name.empty() && a_name.size() <= 256 && text::trim(a_name) == a_name && is_valid_utf8_text(a_name) &&
           std::ranges::none_of(a_name, [](unsigned char a_ch) { return a_ch < 32 || a_ch == 127 || a_ch == '|'; });
}

/// @brief 種別が違う設定を読み捨てない。末尾の設定列がない v28 のイベントは既定値を使う
bool read_event_settings(TimelineEvent &a_event, std::string_view a_settings)
{
    if (a_settings.empty())
    {
        return true;
    }
    switch (a_event.kind)
    {
    case TimelineEventKind::SpawnPrefab:
        return text::parse_number(a_settings, a_event.poolCapacity);
    case TimelineEventKind::Camera:
    {
        std::array<std::string_view, 4> fields;
        return split_fields(a_settings, fields) && text::parse_number(fields[0], a_event.blendSeconds) &&
               text::parse_number(fields[1], a_event.shakeAmplitude) &&
               text::parse_number(fields[2], a_event.shakeSeconds) && text::parse_number(fields[3], a_event.shakeHz);
    }
    case TimelineEventKind::Audio:
    {
        std::array<std::string_view, 3> fields;
        if (!split_fields(a_settings, fields) || (fields[0] != "bgm" && fields[0] != "sfx") ||
            (fields[1] != "0" && fields[1] != "1") || !text::parse_number(fields[2], a_event.gain))
        {
            return false;
        }
        a_event.isBgm = fields[0] == "bgm";
        a_event.loopAudio = fields[1] == "1";
        return true;
    }
    default:
        return false;
    }
}

/// @brief 既定値との比較を検証と書き出しで共用し、種別変更による設定の取り残しを検出する
bool has_camera_settings(const TimelineEvent &a_event)
{
    static const TimelineEvent defaults;
    return a_event.blendSeconds != defaults.blendSeconds || a_event.shakeAmplitude != defaults.shakeAmplitude ||
           a_event.shakeSeconds != defaults.shakeSeconds || a_event.shakeHz != defaults.shakeHz;
}

/// @brief 既存の単発 SE は従来の保存表現を維持する
bool has_audio_settings(const TimelineEvent &a_event)
{
    return a_event.isBgm || a_event.loopAudio || a_event.gain != 1.0f;
}

/// @brief 設定値を再読込できる最短表記にする。有限 double の十進表記と指数に十分な長さを確保する
template <class T> void append_number(std::string &a_text, T a_value)
{
    char buffer[64];
    const auto end = std::to_chars(buffer, buffer + sizeof(buffer), a_value).ptr;
    a_text.append(buffer, end);
}

/// @brief 既定値を変えた種類だけ設定列をまとめて書き、途中の列を省略しない
void append_event_settings(std::string &a_text, const TimelineEvent &a_event)
{
    if (a_event.poolCapacity)
    {
        a_text += '|';
        append_number(a_text, a_event.poolCapacity);
    }
    else if (has_camera_settings(a_event))
    {
        a_text += '|';
        append_number(a_text, a_event.blendSeconds);
        a_text += '|';
        append_number(a_text, a_event.shakeAmplitude);
        a_text += '|';
        append_number(a_text, a_event.shakeSeconds);
        a_text += '|';
        append_number(a_text, a_event.shakeHz);
    }
    else if (has_audio_settings(a_event))
    {
        a_text += a_event.isBgm ? "|bgm|" : "|sfx|";
        a_text += a_event.loopAudio ? "1|" : "0|";
        append_number(a_text, a_event.gain);
    }
}
} // namespace

std::optional<AssetKind> TimelineEvent::asset_kind() const noexcept
{
    switch (kind)
    {
    case TimelineEventKind::SpawnPrefab:
        return AssetKind::Prefab;
    case TimelineEventKind::Audio:
        return AssetKind::Audio;
    case TimelineEventKind::Effect:
        return AssetKind::Effect;
    default:
        return std::nullopt;
    }
}

Result<TimelineInterval> SceneTimeline::resolve_interval(const TimelineEvent &a_event,
                                                         const SplineMotion *a_motion) const
{
    using intervalResult = Result<TimelineInterval>;
    double start = a_event.start;
    double markerRounding = 0;
    if (!a_event.marker.empty())
    {
        if (clock != TimelineClock::Distance || !a_motion)
        {
            return intervalResult::failure({ErrorCategory::InvalidArgument, "Scene.timeline.marker_clock"});
        }
        const auto found = std::ranges::find(a_motion->markers, a_event.marker, &SplineMarker::name);
        if (found == a_motion->markers.end())
        {
            return intervalResult::failure(
                {ErrorCategory::InvalidArgument, "Scene.timeline.marker_missing:" + a_event.marker});
        }
        // M28 の距離は float。例えば 0.1 の保存値が同じ十進表記の double の全長をわずかに超える
        markerRounding = (double{found->distance} - std::nextafter(found->distance, 0.0f)) * 0.5;
        start += found->distance;
    }
    const double end = start + a_event.duration;
    // マーカーの丸めと端点加算の誤差だけを吸収し、正の長さが潰れる区間は拒否する
    const double limit = std::nextafter(length + markerRounding, std::numeric_limits<double>::infinity());
    if (!std::isfinite(length) || length <= 0 || !std::isfinite(end) || a_event.start < 0 || start < 0 ||
        a_event.duration < 0 || end > limit || (a_event.duration > 0 && (end <= start || start >= length)))
    {
        return intervalResult::failure({ErrorCategory::InvalidArgument, "Scene.timeline.interval"});
    }
    return intervalResult::success({(std::min)(start, length), (std::min)(end, length)});
}

Result<void> validate_timelines(const SceneDescriptor &a_descriptor)
{
    std::unordered_map<std::string_view, const SceneObjectDescriptor *> objects;
    for (const auto &object : a_descriptor.objects)
    {
        objects.emplace(object.objectId, &object);
    }
    std::unordered_set<std::string_view> ids;
    const auto validIdentity = [&](const auto &a_item)
    {
        return is_valid_uuid_text(a_item.id) && ids.insert(a_item.id).second && valid_label(a_item.name);
    };
    for (const auto &timeline : a_descriptor.timelines)
    {
        const auto location = " / timeline=" + timeline.id;
        if (!validIdentity(timeline) || !std::isfinite(timeline.length) || timeline.length <= 0)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.timeline.definition" + location});
        }
        const SplineMotion *motion = nullptr;
        if (timeline.clock == TimelineClock::Distance)
        {
            const auto path = objects.find(timeline.splineId);
            if (path == objects.end() || !path->second->spline)
            {
                return Result<void>::failure(
                    {ErrorCategory::InvalidArgument, "Scene.timeline.spline_missing:" + timeline.splineId + location});
            }
            motion = &path->second->spline->motion;
        }
        else if (timeline.clock != TimelineClock::Seconds || !timeline.splineId.empty())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.timeline.clock" + location});
        }

        for (const auto &track : timeline.tracks)
        {
            const auto trackLocation = location + " / track=" + track.id;
            if (!validIdentity(track))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.timeline.track" + trackLocation});
            }
            const auto target = objects.find(track.targetId);
            if (!track.targetId.empty() && target == objects.end())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument,
                                              "Scene.timeline.target_missing:" + track.targetId + trackLocation});
            }
            for (const auto &event : track.events)
            {
                const auto fail = [&](std::string a_reason)
                {
                    return Result<void>::failure(
                        {ErrorCategory::InvalidArgument, a_reason + trackLocation + " / event=" + event.id});
                };
                if (!validIdentity(event) || static_cast<std::size_t>(event.kind) >= k_eventKinds.size())
                {
                    return fail("Scene.timeline.event");
                }
                if (event.asset_kind() ? !is_valid_uuid_text(event.assetId) : !event.assetId.empty())
                {
                    return fail("Scene.timeline.asset:" + event.assetId);
                }
                if (event.kind == TimelineEventKind::Camera &&
                    (target == objects.end() || !target->second->camera))
                {
                    return fail("Scene.timeline.camera_missing:" + track.targetId);
                }
                // プールの全枠を初回に準備するため、破損した入力から極端な数の実体を生成しない
                constexpr std::uint32_t k_maxPoolCapacity = 4096;
                if (event.poolCapacity > k_maxPoolCapacity ||
                    (event.poolCapacity && event.kind != TimelineEventKind::SpawnPrefab))
                {
                    return fail("Scene.timeline.pool_capacity");
                }
                if (has_camera_settings(event) &&
                    (event.kind != TimelineEventKind::Camera || !std::isfinite(event.blendSeconds) ||
                     event.blendSeconds < 0 || !std::isfinite(event.shakeAmplitude) || event.shakeAmplitude < 0 ||
                     !(event.shakeSeconds > 0) || !(event.shakeHz > 0) ||
                     !std::isfinite(event.shakeSeconds * event.shakeHz)))
                {
                    return fail("Scene.timeline.camera_settings");
                }
                if (has_audio_settings(event) && (event.kind != TimelineEventKind::Audio ||
                                                  !std::isfinite(event.gain) || event.gain < 0 || event.gain > 1))
                {
                    return fail("Scene.timeline.audio_settings");
                }
                const auto interval = timeline.resolve_interval(event, motion);
                if (!interval.has_value())
                {
                    return fail(interval.try_error()->operation);
                }
            }
        }
    }
    return Result<void>::success();
}

Result<void> read_timeline_row(std::vector<SceneTimeline> &a_timelines, const text::Line &a_row,
                               const text::KeyValue &a_field)
{
    if (a_field.key == "timeline")
    {
        std::array<std::string_view, 5> fields;
        SceneTimeline timeline;
        if (!split_fields(a_field.value, fields) || (fields[1] != "seconds" && fields[1] != "distance") ||
            !text::parse_number(fields[2], timeline.length))
        {
            return Result<void>::failure(a_row.invalid("Scene.timeline.syntax"));
        }
        timeline.id = fields[0];
        timeline.clock = fields[1] == "seconds" ? TimelineClock::Seconds : TimelineClock::Distance;
        timeline.splineId = fields[3];
        timeline.name = fields[4];
        a_timelines.push_back(std::move(timeline));
        return Result<void>::success();
    }
    if (!a_timelines.empty() && a_field.key == "timeline.track")
    {
        std::array<std::string_view, 3> fields;
        if (!split_fields(a_field.value, fields))
        {
            return Result<void>::failure(a_row.invalid("Scene.timeline.track_syntax"));
        }
        auto &track = a_timelines.back().tracks.emplace_back();
        track.id = fields[0];
        track.targetId = fields[1];
        track.name = fields[2];
        return Result<void>::success();
    }
    if (!a_timelines.empty() && !a_timelines.back().tracks.empty() && a_field.key == "timeline.event")
    {
        std::array<std::string_view, 7> fields;
        std::string_view settings;
        TimelineEvent event;
        if (!split_fields(a_field.value, fields, &settings) || !text::parse_number(fields[2], event.start) ||
            !text::parse_number(fields[3], event.duration))
        {
            return Result<void>::failure(a_row.invalid("Scene.timeline.event_syntax"));
        }
        const auto kind = std::ranges::find(k_eventKinds, fields[1]);
        if (kind == k_eventKinds.end())
        {
            return Result<void>::failure(a_row.invalid("Scene.timeline.kind"));
        }
        event.id = fields[0];
        event.kind = static_cast<TimelineEventKind>(kind - k_eventKinds.begin());
        event.marker = fields[4];
        event.assetId = fields[5];
        event.name = fields[6];
        if (!read_event_settings(event, settings))
        {
            return Result<void>::failure(a_row.invalid("Scene.timeline.event_settings:" + event.id));
        }
        a_timelines.back().tracks.back().events.push_back(std::move(event));
        return Result<void>::success();
    }
    return Result<void>::failure(a_row.invalid("Scene.timeline.row"));
}

void append_timeline(std::string &a_text, const SceneTimeline &a_timeline)
{
    a_text += "timeline=" + a_timeline.id;
    a_text += a_timeline.clock == TimelineClock::Seconds ? "|seconds|" : "|distance|";
    append_number(a_text, a_timeline.length);
    a_text += '|' + a_timeline.splineId + '|' + a_timeline.name + '\n';
    for (const auto &track : a_timeline.tracks)
    {
        a_text += "timeline.track=" + track.id + '|' + track.targetId + '|' + track.name + '\n';
        for (const auto &event : track.events)
        {
            a_text += "timeline.event=" + event.id + '|';
            a_text += k_eventKinds[static_cast<std::size_t>(event.kind)];
            a_text += '|';
            append_number(a_text, event.start);
            a_text += '|';
            append_number(a_text, event.duration);
            a_text += '|' + event.marker + '|' + event.assetId + '|' + event.name;
            append_event_settings(a_text, event);
            a_text += '\n';
        }
    }
}
} // namespace cue

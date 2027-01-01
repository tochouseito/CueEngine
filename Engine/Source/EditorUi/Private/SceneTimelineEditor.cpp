#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace cue
{
namespace
{
struct ComboScope final
{
    /// @brief 項目の確定や例外で早期に戻っても Combo を閉じる
    ~ComboScope()
    {
        ImGui::EndCombo();
    }
};

/// @brief UI の表示名が重複しても保存した ID から選択する。新規作成直後だけ末尾を選ぶ
template <class T> std::size_t selected_index(const std::vector<T> &a_items, std::string &a_id)
{
    const auto found = std::ranges::find(a_items, a_id, &T::id);
    if (found != a_items.end())
    {
        return static_cast<std::size_t>(found - a_items.begin());
    }
    const auto index = a_id.empty() ? a_items.size() - 1 : 0;
    a_id = a_items[index].id;
    return index;
}

/// @brief Scene の親索引をたどり、選択中の Object に依存せず World 距離を求める
Result<void> prepare_route(const Scene &a_scene, std::size_t a_index, SplineComponent &a_route,
                           math::float4x4 &a_translation)
{
    const auto &objects = a_scene.descriptor().objects;
    const auto parents = a_scene.parents();
    auto world = math::float4x4::identity();
    for (std::optional<std::size_t> node = a_index; node; node = parents.empty() ? std::nullopt : parents[*node])
    {
        const auto local = objects[*node].transform->to_matrix();
        if (!local.has_value())
        {
            return Result<void>::failure(*local.try_error());
        }
        world = world * *local.try_value();
    }
    a_translation.values[3] = world.values[3];
    return prepare_editor_spline(a_route, *objects[a_index].spline, world);
}

/// @brief 変更後の定義を再検証し、同じ Timeline への編集だけ再生位置を引き継いで一時停止する
Result<void> sync_preview(EditorUiState::TimelinePanel &a_panel, const SceneDocument &a_document,
                          const SceneTimeline &a_timeline)
{
    if (a_panel.player && a_panel.player->definition().id == a_timeline.id && a_panel.revision == a_document.revision())
    {
        return Result<void>::success();
    }
    // 停止中や終端到達後は次の再生方向に従って始点または終点から開始する
    const bool restore =
        a_panel.player && a_panel.player->definition().id == a_timeline.id &&
        (a_panel.player->state() == TimelineState::Playing || a_panel.player->state() == TimelineState::Paused);
    const auto position = restore ? (std::min)(a_panel.player->position(), a_timeline.length) : 0;
    a_panel.player.reset();
    a_panel.drag.reset();
    a_panel.error.clear();
    a_panel.route = {};
    const bool distance = a_timeline.clock == TimelineClock::Distance;
    if (distance)
    {
        const auto &objects = a_document.scene().descriptor().objects;
        const auto path = std::ranges::find(objects, a_timeline.splineId, &SceneObjectDescriptor::objectId);
        if (path == objects.end() || !path->spline)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Editor.timeline.spline_missing"});
        }
        auto prepared = prepare_route(a_document.scene(), static_cast<std::size_t>(path - objects.begin()),
                                      a_panel.route, a_panel.translation);
        if (!prepared.has_value())
        {
            return prepared;
        }
    }
    auto player = TimelinePlayer::create(a_timeline, distance ? &a_panel.route.motion() : nullptr);
    if (!player.has_value())
    {
        return Result<void>::failure(*player.try_error());
    }
    a_panel.player.emplace(player.take_value());
    a_panel.revision = a_document.revision();
    return restore ? a_panel.player->seek(position) : Result<void>::success();
}

/// @brief 途中の数字や空欄で既存のイベントを無効にしないよう Enter で確定する
bool edit_number(const char *a_label, double &a_value)
{
    ImGui::SetNextItemWidth(98);
    return ImGui::InputDouble(a_label, &a_value, 0, 0, "%.6g", ImGuiInputTextFlags_EnterReturnsTrue) &&
           std::isfinite(a_value);
}

/// @brief Scene の名称上限に終端を加える。編集状態は ImGui が Widget ごとに保持する
std::optional<std::string> edit_name(const char *a_label, const std::string &a_name)
{
    std::array<char, 257> buffer{};
    std::ranges::copy(a_name, buffer.begin());
    ImGui::SetNextItemWidth(180);
    if (ImGui::InputText(a_label, buffer.data(), buffer.size(), ImGuiInputTextFlags_EnterReturnsTrue))
    {
        return buffer.data();
    }
    return {};
}

/// @brief 操作ごとに完全な定義を一つだけ渡し、古い Document への反映を防ぐ
void submit(const SceneDocument &a_document, std::vector<EditorAction> &a_actions, SceneTimeline a_next,
            bool a_remove = false)
{
    emit_editor_action(a_actions, EditorActionKind::EditTimeline);
    a_actions.back().timeline = {a_document.scene().descriptor().sceneId, a_document.revision(), std::move(a_next),
                                 a_remove};
}

/// @brief 新規作成時に基準を決め、既存イベントの秒と距離を暗黙に変換しない
bool draw_selector(EditorUiState::TimelinePanel &a_panel, const SceneDocument &a_document,
                   const EditorUiContext &a_context, std::vector<EditorAction> &a_actions)
{
    const auto &scene = a_document.scene().descriptor();
    const auto &items = scene.timelines;
    const auto *current = items.empty() ? nullptr : &items[selected_index(items, a_panel.timelineId)];
    ImGui::SetNextItemWidth(188);
    if (ImGui::BeginCombo("##Timeline", current ? current->name.c_str() : a_context.text("None", "なし")))
    {
        ComboScope combo;
        for (const auto &item : items)
        {
            EditorIdScope id(item.id.c_str());
            if (ImGui::Selectable(item.name.c_str(), &item == current))
            {
                a_panel.timelineId = item.id;
                return true;
            }
        }
    }
    const auto create = [&](double a_length, const std::string &a_splineId)
    {
        SceneTimeline timeline;
        timeline.name = "Timeline " + std::to_string(items.size() + 1);
        timeline.clock = a_splineId.empty() ? TimelineClock::Seconds : TimelineClock::Distance;
        timeline.splineId = a_splineId;
        timeline.length = a_length;
        submit(a_document, a_actions, std::move(timeline));
        a_panel.timelineId.clear();
    };
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("+ Seconds###NewSeconds", "+ 秒###NewSeconds")))
    {
        create(10, {});
        return true;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("+ Distance###NewDistance", "+ 距離###NewDistance")))
    {
        ImGui::OpenPopup("TimelinePath");
    }
    if (ImGui::BeginPopup("TimelinePath"))
    {
        EditorPopupScope popup;
        bool found = false;
        for (std::size_t i = 0; i < scene.objects.size(); ++i)
        {
            const auto &object = scene.objects[i];
            if (!object.spline)
            {
                continue;
            }
            found = true;
            EditorIdScope id(object.objectId.c_str());
            if (ImGui::Selectable(object.name.c_str()))
            {
                SplineComponent route;
                auto translation = math::float4x4::identity();
                const auto ready = prepare_route(a_document.scene(), i, route, translation);
                if (ready.has_value())
                {
                    const auto length = route.length();
                    if (length.has_value() && *length.try_value() > 0)
                    {
                        create(*length.try_value(), object.objectId);
                        return true;
                    }
                }
                a_panel.error = a_context.text("Invalid spline length", "経路の長さを取得できません");
            }
        }
        if (!found)
        {
            ImGui::TextUnformatted(a_context.text("Add a Spline first", "先に Spline を追加してください"));
        }
    }
    if (!current)
    {
        a_panel.player.reset();
        return true;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Delete Timeline", "タイムライン削除")))
    {
        submit(a_document, a_actions, *current, true);
        return true;
    }
    const auto synced = sync_preview(a_panel, a_document, *current);
    if (!synced.has_value())
    {
        a_panel.error = synced.try_error()->operation;
        return true;
    }
    return false;
}

/// @brief 再生中だけ時刻を進める。通知をゲームに流さず、選択と再生操作を Scene 履歴から分離する
void draw_transport(EditorUiState::TimelinePanel &a_panel, const EditorUiContext &a_context)
{
    auto &player = *a_panel.player;
    const auto check = [&](const Result<void> &a_result)
    {
        if (!a_result.has_value())
        {
            player.pause();
            a_panel.error = a_result.try_error()->operation;
        }
    };
    if (player.state() == TimelineState::Playing)
    {
        check(player.advance(ImGui::GetIO().DeltaTime));
    }
    if (ImGui::Button(a_context.text("Play###TimelinePlay", "再生###TimelinePlay")))
    {
        check(player.play(a_panel.loop, a_panel.speed));
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Pause###TimelinePause", "一時停止###TimelinePause")))
    {
        player.pause();
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Stop###TimelineStop", "停止###TimelineStop")))
    {
        player.stop();
    }
    ImGui::SameLine();
    if (ImGui::Checkbox(a_context.text("Loop", "ループ"), &a_panel.loop) && player.state() == TimelineState::Playing)
    {
        check(player.play(a_panel.loop, a_panel.speed));
    }
    ImGui::SameLine();
    double speed = a_panel.speed;
    if (edit_number(player.definition().clock == TimelineClock::Distance ? "m/s" : a_context.text("Speed", "倍率"),
                    speed))
    {
        a_panel.speed = speed;
        check(player.set_speed(speed));
    }
    ImGui::SameLine();
    double position = player.position();
    if (edit_number(a_context.text("Position", "再生位置"), position))
    {
        player.pause();
        check(player.seek(std::clamp(position, 0.0, player.definition().length)));
    }
    ImGui::SameLine();
    ImGui::Text(a_context.text("Active: %zu", "区間内: %zu"), player.active_count());
}

/// @brief 列の追加と削除は別の操作とし、同じ位置のイベントも保存順を指定できるようにする
template <class T>
std::optional<std::size_t> edit_order(const std::vector<T> &a_items, std::size_t a_index,
                                      const EditorUiContext &a_context)
{
    ImGui::SameLine();
    {
        EditorDisabledScope disabled(a_index == 0);
        if (ImGui::Button(a_context.text("Up###MoveUp", "上へ###MoveUp")))
        {
            return a_index - 1;
        }
    }
    ImGui::SameLine();
    {
        EditorDisabledScope disabled(a_index + 1 == a_items.size());
        if (ImGui::Button(a_context.text("Down###MoveDown", "下へ###MoveDown")))
        {
            return a_index + 1;
        }
    }
    return {};
}

/// @brief 必須の Asset 参照は種別と同時に決定し、Scene に未割り当ての中間状態を作らない
bool edit_kind(TimelineEvent &a_event, bool a_hasCamera, const EditorUiContext &a_context)
{
    const std::array names{a_context.text("Signal", "通知"), "Prefab", a_context.text("Camera", "カメラ"),
                           a_context.text("Audio", "音声"), a_context.text("Effect", "エフェクト")};
    const auto current = static_cast<std::size_t>(a_event.kind);
    const auto asset = std::ranges::find(a_context.scriptReferences, a_event.assetId, &EditorScriptReferenceChoice::id);
    ImGui::SetNextItemWidth(156);
    if (ImGui::BeginCombo("##EventKind", names[current]))
    {
        ComboScope combo;
        if (ImGui::Selectable(names[0], current == 0))
        {
            a_event.kind = TimelineEventKind::Signal;
            a_event.assetId.clear();
            return true;
        }
        {
            EditorDisabledScope disabled(!a_hasCamera);
            if (ImGui::Selectable(names[2], current == 2))
            {
                a_event.kind = TimelineEventKind::Camera;
                a_event.assetId.clear();
                return true;
            }
            if (!a_hasCamera && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            {
                ImGui::SetTooltip("%s",
                                  a_context.text("Assign a camera to the track", "対象にカメラを指定してください"));
            }
        }
        for (const auto kind : {TimelineEventKind::SpawnPrefab, TimelineEventKind::Audio, TimelineEventKind::Effect})
        {
            const auto property =
                kind == TimelineEventKind::SpawnPrefab ? ScriptPropertyKind::Prefab : ScriptPropertyKind::Asset;
            const auto type = kind == TimelineEventKind::Audio    ? ScriptAssetKind::Audio
                              : kind == TimelineEventKind::Effect ? ScriptAssetKind::Effect
                                                                  : ScriptAssetKind::Any;
            ImGui::SeparatorText(names[static_cast<std::size_t>(kind)]);
            for (const auto &choice : a_context.scriptReferences)
            {
                if (choice.matches(property, type))
                {
                    EditorIdScope id(choice.id.c_str());
                    if (ImGui::Selectable(choice.name.c_str(), a_event.assetId == choice.id))
                    {
                        a_event.kind = kind;
                        a_event.assetId = choice.id;
                        return true;
                    }
                }
            }
        }
    }
    if (!a_event.assetId.empty())
    {
        ImGui::SameLine();
        ImGui::TextUnformatted(asset == a_context.scriptReferences.end() ? a_event.assetId.c_str()
                                                                         : asset->name.c_str());
    }
    return false;
}

/// @brief 時間と距離の両方で、再生先に渡す各値を同じ単位で確定する
void edit_event_settings(TimelineEvent &a_event, const EditorUiContext &a_context)
{
    const auto scalar = [](const char *a_label, float &a_value)
    {
        ImGui::SetNextItemWidth(98);
        float value = a_value;
        if (ImGui::InputFloat(a_label, &value, 0, 0, "%.6g", ImGuiInputTextFlags_EnterReturnsTrue))
        {
            a_value = value;
        }
    };
    const auto number = [](const char *a_label, double &a_value)
    {
        double value = a_value;
        if (edit_number(a_label, value))
        {
            a_value = value;
        }
    };
    switch (a_event.kind)
    {
    case TimelineEventKind::SpawnPrefab:
    {
        ImGui::SetNextItemWidth(98);
        int capacity = static_cast<int>(a_event.poolCapacity);
        if (ImGui::InputInt(a_context.text("Pool capacity (0 = direct)", "プール容量 (0 は通常生成)"), &capacity, 0, 0,
                            ImGuiInputTextFlags_EnterReturnsTrue) &&
            capacity >= 0)
        {
            a_event.poolCapacity = static_cast<std::uint32_t>(capacity);
        }
        break;
    }
    case TimelineEventKind::Camera:
        number(a_context.text("Blend (s)", "ブレンド (秒)"), a_event.blendSeconds);
        ImGui::SameLine();
        scalar(a_context.text("Shake XY (m)", "揺れ幅 XY (m)"), a_event.shakeAmplitude);
        if (a_event.shakeAmplitude > 0)
        {
            number(a_context.text("Shake (s)", "揺れ時間 (秒)"), a_event.shakeSeconds);
            ImGui::SameLine();
            number(a_context.text("Frequency (Hz)", "周波数 (Hz)"), a_event.shakeHz);
        }
        break;
    case TimelineEventKind::Audio:
        if (ImGui::RadioButton("SE", !a_event.isBgm))
        {
            a_event.isBgm = false;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("BGM", a_event.isBgm))
        {
            a_event.isBgm = true;
        }
        ImGui::SameLine();
        ImGui::Checkbox(a_context.text("Loop audio", "音声ループ"), &a_event.loopAudio);
        ImGui::SameLine();
        scalar(a_context.text("Gain (0-1)", "音量 (0-1)"), a_event.gain);
        break;
    default:
        break;
    }
}

/// @brief 同時刻に重なったイベントも一覧から個別に選択し、マーカー相対値を直接編集する
std::optional<SceneTimeline> edit_events(EditorUiState::TimelinePanel &a_panel, std::size_t a_track, bool a_hasCamera,
                                         const EditorUiContext &a_context)
{
    const auto &timeline = a_panel.player->definition();
    const auto &events = timeline.tracks[a_track].events;
    if (events.empty())
    {
        return {};
    }
    ImGui::SeparatorText(a_context.text("Event", "イベント"));
    const auto i = selected_index(events, a_panel.eventId);
    const auto &event = events[i];
    ImGui::SetNextItemWidth(180);
    if (ImGui::BeginCombo("##Event", event.name.c_str()))
    {
        ComboScope combo;
        for (const auto &entry : events)
        {
            EditorIdScope id(entry.id.c_str());
            if (ImGui::Selectable(entry.name.c_str(), entry.id == event.id))
            {
                a_panel.eventId = entry.id;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%.3f", entry.start);
        }
    }
    EditorIdScope id(event.id.c_str());
    if (auto move = edit_order(events, i, a_context))
    {
        auto next = timeline;
        auto &items = next.tracks[a_track].events;
        std::swap(items[i], items[*move]);
        return next;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Delete Event###DeleteEvent", "イベント削除###DeleteEvent")))
    {
        auto next = timeline;
        auto &items = next.tracks[a_track].events;
        items.erase(items.begin() + i);
        return next;
    }

    auto changed = event;
    auto name = edit_name(a_context.text("Name", "名前"), event.name);
    if (name)
    {
        changed.name = std::move(*name);
    }
    ImGui::SameLine();
    if (edit_kind(changed, a_hasCamera, a_context) && changed.kind != event.kind)
    {
        // 異種の設定は引き継がず、同種の素材差し替えでは音量やプール容量を保持する
        changed = TimelineEvent{changed.id,       changed.name,   changed.kind,   changed.start,
                                changed.duration, changed.marker, changed.assetId};
    }
    if (timeline.clock == TimelineClock::Distance)
    {
        ImGui::SetNextItemWidth(180);
        if (ImGui::BeginCombo(a_context.text("Marker", "基準点"),
                              event.marker.empty() ? a_context.text("Origin", "始点") : event.marker.c_str()))
        {
            ComboScope combo;
            if (ImGui::Selectable(a_context.text("Origin", "始点"), event.marker.empty()))
            {
                const auto resolved = timeline.resolve_interval(event, &a_panel.route.motion());
                if (resolved.has_value())
                {
                    changed.start = resolved.try_value()->start;
                    changed.marker.clear();
                }
            }
            for (const auto &marker : a_panel.route.motion().markers)
            {
                EditorIdScope markerId(marker.name.c_str());
                TimelineEvent anchored;
                anchored.marker = marker.name;
                anchored.duration = event.duration;
                EditorDisabledScope disabled(!timeline.resolve_interval(anchored, &a_panel.route.motion()).has_value());
                if (ImGui::Selectable(marker.name.c_str(), event.marker == marker.name))
                {
                    changed.marker = marker.name;
                    changed.start = 0;
                }
            }
        }
        ImGui::SameLine();
    }
    const auto *label = event.marker.empty() ? a_context.text("Start", "開始") : a_context.text("Offset", "差分");
    double start = event.start;
    double duration = event.duration;
    if (edit_number(label, start))
    {
        changed.start = start;
    }
    ImGui::SameLine();
    if (edit_number(a_context.text("Duration", "区間長"), duration))
    {
        changed.duration = duration;
    }
    edit_event_settings(changed, a_context);
    if (changed != event)
    {
        auto next = timeline;
        next.tracks[a_track].events[i] = std::move(changed);
        return next;
    }
    return {};
}

/// @brief 選択した Track の対象は Inspector と同じ検索と Hierarchy からの Drop に対応する
std::optional<SceneTimeline> edit_tracks(const SceneDocument &a_document, const EditorUiContext &a_context,
                                         EditorUiState &a_state)
{
    auto &panel = a_state.timeline;
    const auto &timeline = panel.player->definition();
    if (ImGui::Button(a_context.text("+ Track###AddTrack", "+ トラック###AddTrack")))
    {
        auto next = timeline;
        next.tracks.emplace_back().name = "Track " + std::to_string(timeline.tracks.size() + 1);
        panel.trackId.clear();
        return next;
    }
    if (timeline.tracks.empty())
    {
        return {};
    }
    const auto i = selected_index(timeline.tracks, panel.trackId);
    const auto &track = timeline.tracks[i];
    EditorIdScope id(track.id.c_str());
    if (auto move = edit_order(timeline.tracks, i, a_context))
    {
        auto next = timeline;
        std::swap(next.tracks[i], next.tracks[*move]);
        return next;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Delete Track###DeleteTrack", "トラック削除###DeleteTrack")))
    {
        auto next = timeline;
        next.tracks.erase(next.tracks.begin() + i);
        return next;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("+ Event at head###AddEvent", "+ 現在位置にイベント###AddEvent")))
    {
        auto next = timeline;
        auto &event = next.tracks[i].events.emplace_back();
        event.name = "Event " + std::to_string(track.events.size() + 1);
        event.start = panel.player->position();
        panel.eventId.clear();
        return next;
    }

    if (auto name = edit_name(a_context.text("Track", "トラック"), track.name))
    {
        auto next = timeline;
        next.tracks[i].name = std::move(*name);
        return next;
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(a_context.text("Target", "対象"));
    ImGui::SameLine();
    const auto &objects = a_document.scene().descriptor().objects;
    ScriptPropertyValue target;
    target.kind = ScriptPropertyKind::Object;
    target.text = track.targetId;
    ImGui::SetNextItemWidth(-1);
    if (draw_inspector_reference("##TimelineTarget", a_context.text("None", "なし"), target, ScriptAssetKind::Any,
                                 objects, a_context, a_state, true))
    {
        auto next = timeline;
        next.tracks[i].targetId = std::move(target.text);
        return next;
    }
    const auto object = std::ranges::find(objects, track.targetId, &SceneObjectDescriptor::objectId);
    return edit_events(panel, i, object != objects.end() && object->camera, a_context);
}

/// @brief 時間軸全体の変更を先に処理し、同じ Frame の残りの操作に旧定義を使わない
std::optional<SceneTimeline> edit_definition(const SceneDocument &a_document, const EditorUiContext &a_context,
                                             EditorUiState &a_state)
{
    auto &panel = a_state.timeline;
    const auto &timeline = panel.player->definition();
    EditorIdScope id(timeline.id.c_str());
    if (auto name = edit_name(a_context.text("Name", "名前"), timeline.name))
    {
        auto next = timeline;
        next.name = std::move(*name);
        return next;
    }
    ImGui::SameLine();
    double length = timeline.length;
    const bool distance = timeline.clock == TimelineClock::Distance;
    if (edit_number(distance ? a_context.text("Length (m)", "全長 (m)") : a_context.text("Length (s)", "長さ (秒)"),
                    length))
    {
        auto next = timeline;
        next.length = length;
        return next;
    }
    if (distance)
    {
        ImGui::SameLine();
        ImGui::TextUnformatted("Spline");
        ImGui::SameLine();
        ScriptPropertyValue spline;
        spline.kind = ScriptPropertyKind::Object;
        spline.text = timeline.splineId;
        ImGui::SetNextItemWidth(-1);
        if (draw_inspector_reference("##TimelineSpline", "Spline", spline, ScriptAssetKind::Any,
                                     a_document.scene().descriptor().objects, a_context, a_state, true, std::nullopt,
                                     {{}, true}) &&
            !spline.text.empty())
        {
            auto next = timeline;
            next.splineId = std::move(spline.text);
            return next;
        }
    }
    draw_transport(panel, a_context);
    // 新規項目の ID が確定した最初の Frame から、目盛と編集欄の選択を一致させる
    if (!timeline.tracks.empty())
    {
        const auto &events = timeline.tracks[selected_index(timeline.tracks, panel.trackId)].events;
        if (!events.empty())
        {
            selected_index(events, panel.eventId);
        }
        else
        {
            panel.eventId.clear();
        }
    }
    if (auto changed = draw_timeline_canvas(panel))
    {
        return changed;
    }
    return edit_tracks(a_document, a_context, a_state);
}
} // namespace

void draw_scene_timeline(const SceneDocument &a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                         std::vector<EditorAction> &a_actions)
{
    auto &panel = a_state.timeline;
    if (!panel.isVisible || !a_context.isProjectOpen || a_context.isPlaying || a_context.isPlayBusy ||
        a_document.is_prefab())
    {
        if (panel.isVisible || panel.player || !panel.sceneId.empty())
        {
            panel = {};
        }
        return;
    }
    const auto &scene = a_document.scene().descriptor();
    if (panel.sceneId != scene.sceneId)
    {
        panel = {};
        panel.isVisible = true;
        panel.sceneId = scene.sceneId;
    }
    panel.cursor.reset();
    ImGui::SetNextWindowSize({860, 460}, ImGuiCond_FirstUseEver);
    PanelScope window(a_context.text("Timeline###SceneTimeline", "タイムライン###SceneTimeline"),
                      ImGuiWindowFlags_HorizontalScrollbar, &panel.isVisible);
    if (!panel.isVisible)
    {
        panel = {};
        return;
    }
    if (!window.is_visible() || a_document.is_transform_editing())
    {
        panel.drag.reset();
        if (panel.player)
        {
            panel.player->pause();
        }
        if (window.is_visible())
        {
            ImGui::TextUnformatted(
                a_context.text("Finish editing the transform", "Transform の編集を確定してください"));
        }
        return;
    }
    if (!draw_selector(panel, a_document, a_context, a_actions))
    {
        if (auto changed = edit_definition(a_document, a_context, a_state))
        {
            submit(a_document, a_actions, std::move(*changed));
        }
        if (panel.player->definition().clock == TimelineClock::Distance)
        {
            const auto sample = panel.route.evaluate_distance(panel.player->position());
            if (sample.has_value())
            {
                panel.cursor = sample.try_value()->position;
            }
            else
            {
                panel.error = sample.try_error()->operation;
            }
        }
    }
    if (!panel.error.empty())
    {
        ImGui::TextWrapped("%s", panel.error.c_str());
    }
}
} // namespace cue

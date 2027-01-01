#include "EditorUiPanels.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>

namespace cue
{
namespace
{
constexpr auto k_headColor = IM_COL32(255, 100, 187, 255);

/// @brief 目盛と各行の座標変換を揃え、端にあるイベントも中央をつかめるよう余白を取る
struct Scale final
{
    float left;
    float width;
    double length;

    /// @brief 先に正規化し、長い Timeline でも描画時だけ float に変換する
    [[nodiscard]] float pixel(double a_position) const
    {
        return left + width * static_cast<float>(a_position / length);
    }

    /// @brief 行の外までドラッグした場合は端点に留める
    [[nodiscard]] double position() const
    {
        return length * std::clamp((ImGui::GetIO().MousePos.x - left) / width, 0.0f, 1.0f);
    }
};

/// @brief 目盛上の操作は Player だけを変更し、通過した単発イベントを実行しない
void draw_ruler(EditorUiState::TimelinePanel &a_panel, const Scale &a_scale, float a_width)
{
    auto &player = *a_panel.player;
    const auto top = ImGui::GetCursorScreenPos();
    const auto height = ImGui::GetFrameHeight() + 9;
    ImGui::InvisibleButton("##TimelineRuler", {a_width, height});
    if (ImGui::IsMousePosValid() && (ImGui::IsItemActive() || ImGui::IsItemClicked() ||
                                     (ImGui::IsItemDeactivated() && ImGui::IsMouseReleased(ImGuiMouseButton_Left))))
    {
        player.pause();
        const auto seek = player.seek(a_scale.position());
        if (!seek.has_value())
        {
            a_panel.error = seek.try_error()->operation;
        }
    }

    auto &draw = *ImGui::GetWindowDrawList();
    draw.AddRectFilled(top, {top.x + a_width, top.y + height}, IM_COL32(35, 41, 53, 255));
    const bool distance = player.definition().clock == TimelineClock::Distance;
    char label[48];
    std::snprintf(label, sizeof(label), "%.3f %s", player.position(), distance ? "m" : "s");
    draw.AddText({top.x + 6, top.y + 4}, k_headColor, label);
    const auto divisions = std::clamp(static_cast<int>(a_scale.width / 84), 1, 20);
    for (int i = 0; i <= divisions; ++i)
    {
        const auto value = a_scale.length * (static_cast<double>(i) / divisions);
        const auto x = a_scale.pixel(value);
        std::snprintf(label, sizeof(label), "%.5g", value);
        const float left = (std::min)(x, top.x + a_width - ImGui::CalcTextSize(label).x - 3);
        draw.AddText({left, top.y + 2}, IM_COL32_WHITE, label);
        draw.AddLine({x, top.y + height - 8}, {x, top.y + height}, IM_COL32_WHITE);
    }
    for (const auto &marker : a_panel.route.motion().markers)
    {
        if (marker.distance <= a_scale.length)
        {
            const auto x = a_scale.pixel(marker.distance);
            draw.AddTriangleFilled({x - 5, top.y + height - 8}, {x + 5, top.y + height - 8}, {x, top.y + height},
                                   IM_COL32(255, 219, 90, 255));
            if (ImGui::IsItemHovered() && std::abs(ImGui::GetIO().MousePos.x - x) <= 5)
            {
                ImGui::SetTooltip("%s (%.3f m)", marker.name.c_str(), marker.distance);
            }
        }
    }
    const auto x = a_scale.pixel(player.position());
    draw.AddLine({x, top.y}, {x, top.y + height}, k_headColor, 2);
}

/// @brief 区間の帯と開始点を描画し、最も近い開始点を操作対象にする
const TimelineEvent *draw_events(EditorUiState::TimelinePanel &a_panel, const TimelineTrack &a_track,
                                 const Scale &a_scale, float a_center)
{
    const auto &timeline = a_panel.player->definition();
    auto &draw = *ImGui::GetWindowDrawList();
    const TimelineEvent *hit = nullptr;
    float nearest = 10;
    for (const auto &event : a_track.events)
    {
        const auto resolved = timeline.resolve_interval(event, &a_panel.route.motion());
        if (!resolved.has_value())
        {
            continue;
        }
        const auto interval = *resolved.try_value();
        const bool selected = event.id == a_panel.eventId;
        const auto start =
            selected && a_panel.drag ? interval.start + (a_panel.drag->start - event.start) : interval.start;
        const auto x = a_scale.pixel(start);
        const auto end = a_scale.pixel((std::min)(start + event.duration, timeline.length));
        const bool active = start <= a_panel.player->position() && a_panel.player->position() < start + event.duration;
        const auto color = selected ? IM_COL32(255, 191, 85, 255) : IM_COL32(92, 194, 249, 255);
        if (event.duration > 0)
        {
            draw.AddRectFilled({x, a_center - 5}, {end, a_center + 5},
                               active ? IM_COL32(90, 212, 146, 255) : IM_COL32(58, 112, 161, 255), 2);
        }
        draw.AddQuadFilled({x, a_center - 7}, {x + 7, a_center}, {x, a_center + 7}, {x - 7, a_center}, color);
        const float delta = std::abs(ImGui::GetIO().MousePos.x - x);
        if (delta < nearest || (delta == nearest && selected))
        {
            hit = &event;
            nearest = delta;
        }
    }
    return hit;
}

/// @brief マーカーからの相対値と区間長を保って移動し、離したときだけ履歴に積む
std::optional<SceneTimeline> move_event(EditorUiState::TimelinePanel &a_panel, std::size_t a_track,
                                        const Scale &a_scale)
{
    const auto &timeline = a_panel.player->definition();
    const auto &events = timeline.tracks[a_track].events;
    const auto it = std::ranges::find(events, a_panel.eventId, &TimelineEvent::id);
    if (it == events.end() || ImGui::IsKeyPressed(ImGuiKey_Escape))
    {
        a_panel.drag.reset();
        return {};
    }
    // 離した Frame では IsMouseDragging が false でも最後の移動分を反映する
    const auto delta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left);
    if (ImGui::IsMousePosValid() && (delta.x != 0 || delta.y != 0 || a_panel.drag->start != it->start))
    {
        auto point = timeline.resolve_interval(*it, &a_panel.route.motion());
        if (point.has_value())
        {
            const double base = point.try_value()->start - it->start;
            a_panel.drag->start = std::clamp(a_scale.position() - a_panel.drag->offset, 0.0,
                                             (std::max)(0.0, timeline.length - base - it->duration));
        }
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
    {
        const auto start = a_panel.drag->start;
        a_panel.drag.reset();
        if (start != it->start)
        {
            auto next = timeline;
            next.tracks[a_track].events[static_cast<std::size_t>(it - events.begin())].start = start;
            return next;
        }
    }
    return {};
}
} // namespace

std::optional<SceneTimeline> draw_timeline_canvas(EditorUiState::TimelinePanel &a_panel)
{
    const auto &timeline = a_panel.player->definition();
    const float width = (std::max)(ImGui::GetContentRegionAvail().x, 240.0f);
    const float nameWidth = (std::min)(width * 0.31f, 180.0f);
    const Scale scale{ImGui::GetCursorScreenPos().x + nameWidth + 9, width - nameWidth - 18, timeline.length};
    draw_ruler(a_panel, scale, width);
    const float height = ImGui::GetFrameHeight() + 6;
    auto &draw = *ImGui::GetWindowDrawList();
    for (std::size_t i = 0; i < timeline.tracks.size(); ++i)
    {
        const auto &track = timeline.tracks[i];
        const auto top = ImGui::GetCursorScreenPos();
        const auto center = top.y + height / 2;
        ImGui::InvisibleButton(track.id.c_str(), {width, height});
        const bool selected = a_panel.trackId == track.id;
        draw.AddRectFilled(top, {top.x + width, top.y + height},
                           selected ? IM_COL32(47, 70, 93, 255) : IM_COL32(42, 47, 58, 255));
        draw.PushClipRect(top, {top.x + nameWidth, top.y + height}, true);
        draw.AddText({top.x + 6, center - ImGui::GetFontSize() / 2}, IM_COL32_WHITE, track.name.c_str());
        draw.PopClipRect();
        const auto *hit = draw_events(a_panel, track, scale, center);
        const auto x = scale.pixel(a_panel.player->position());
        draw.AddLine({x, top.y}, {x, top.y + height}, k_headColor, 2);
        if (ImGui::IsItemHovered() && hit)
        {
            ImGui::SetTooltip("%s  +%.3f", hit->name.c_str(), hit->duration);
        }
        if (ImGui::IsItemClicked())
        {
            a_panel.trackId = track.id;
            a_panel.eventId = hit ? hit->id : std::string{};
            if (hit)
            {
                a_panel.player->pause();
                a_panel.drag = EditorUiState::TimelinePanel::Drag{scale.position() - hit->start, hit->start};
            }
        }
        if (a_panel.drag && track.id == a_panel.trackId)
        {
            if (auto next = move_event(a_panel, i, scale))
            {
                return next;
            }
        }
    }
    return {};
}
} // namespace cue

#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <string>
#include <utility>

#include <Math/Curves.h>
#include <Math/Spline.h>

namespace cue
{
namespace
{
using Handle = EditorUiState::SplineEdit::Handle;

/// @brief 入接線の解釈には直前の区間の補間方法を使う。閉路の先頭は末尾を参照する
[[nodiscard]] math::SplineInterpolation segment_mode(const SceneSplineDescriptor &a_path, std::size_t a_index,
                                                     Handle a_handle)
{
    if (a_handle == Handle::Incoming)
    {
        a_index = a_index == 0 ? a_path.points.size() - 1 : a_index - 1;
    }
    return a_path.points[a_index].interpolation;
}

/// @brief Hermite の端点微分は Bézier のハンドル長の 3 倍
[[nodiscard]] float tangent_scale(math::SplineInterpolation a_mode)
{
    return a_mode == math::SplineInterpolation::Hermite ? 3.0f : 1.0f;
}

/// @brief 区間中央で分割する。両端の接線も半区間用に縮め、挿入前の曲線を保つ
void split_segment(SceneSplineDescriptor &a_path, std::size_t a_index)
{
    auto &points = a_path.points;
    auto &start = points[a_index];
    auto &end = points[(a_index + 1) % points.size()];
    math::SplineControlPoint middle;
    middle.interpolation = start.interpolation;
    middle.speed = start.speed;
    if (start.interpolation == math::SplineInterpolation::Linear)
    {
        middle.position = math::lerp(start.position, end.position, 0.5f);
    }
    else
    {
        const auto controls = spline_controls(start, end);
        const auto center = math::lerp(controls[1], controls[2], 0.5f);
        const auto left = math::lerp(math::lerp(controls[0], controls[1], 0.5f), center, 0.5f);
        const auto right = math::lerp(center, math::lerp(controls[2], controls[3], 0.5f), 0.5f);
        middle.position = math::lerp(left, right, 0.5f);
        middle.inTangent = middle.outTangent = (right - left) * (0.5f * tangent_scale(start.interpolation));
        start.outTangent = start.outTangent * 0.5f;
        end.inTangent = end.inTangent * 0.5f;
    }
    points.insert(points.begin() + a_index + 1, middle);
}
} // namespace

std::array<math::float3, 4> spline_controls(const math::SplineControlPoint &a_start,
                                            const math::SplineControlPoint &a_end)
{
    const float factor = 1.0f / tangent_scale(a_start.interpolation);
    return {a_start.position, a_start.position + a_start.outTangent * factor, a_end.position - a_end.inTangent * factor,
            a_end.position};
}

bool EditorUiState::SplineEdit::has_handle(const SceneSplineDescriptor &a_path, Handle a_handle) const
{
    if (a_handle == Handle::Point)
    {
        return true;
    }
    if (!a_path.isClosed && (a_handle == Handle::Incoming ? index == 0 : index + 1 == a_path.points.size()))
    {
        return false;
    }
    return segment_mode(a_path, index, a_handle) != math::SplineInterpolation::Linear;
}

math::float3 EditorUiState::SplineEdit::position(const SceneSplineDescriptor &a_path, Handle a_handle) const
{
    const auto &point = a_path.points[index];
    if (a_handle == Handle::Point)
    {
        return point.position;
    }
    const float factor = 1.0f / tangent_scale(segment_mode(a_path, index, a_handle));
    return a_handle == Handle::Incoming ? point.position - point.inTangent * factor
                                        : point.position + point.outTangent * factor;
}

void EditorUiState::SplineEdit::move_to(math::float3 a_position)
{
    auto &point = draft->points[index];
    const float scale = tangent_scale(segment_mode(*draft, index, handle));
    if (handle == Handle::Incoming)
    {
        point.inTangent = (point.position - a_position) * scale;
    }
    else if (handle == Handle::Outgoing)
    {
        point.outTangent = (a_position - point.position) * scale;
    }
    else
    {
        point.position = a_position;
    }
}

Result<void> prepare_editor_spline(SplineComponent &a_route, const SceneSplineDescriptor &a_path,
                                   const math::float4x4 &a_world)
{
    auto points = a_path.points;
    // 除外した平行移動は投影時に戻す。原点から離れた配置でも接線や短い区間の精度を保つ
    for (auto &point : points)
    {
        for (auto *vector : {&point.position, &point.inTangent, &point.outTangent})
        {
            auto value = math::transform_direction(*vector, a_world);
            if (!value.has_value())
            {
                return Result<void>::failure(*value.try_error());
            }
            *vector = value.take_value();
        }
    }
    return a_route.set_points(std::move(points), a_path.isClosed, a_path.motion);
}

void EditorUiState::SplineEdit::update_preview(const SceneSplineDescriptor &a_path, const EditorUiContext &a_context)
{
    const auto &selection = a_context.sceneViewSelection;
    if (draft || !selection || selection->objectId != objectId)
    {
        preview = {};
        return;
    }
    if (!preview.travel || preview.world != selection->world)
    {
        preview = {};
        preview.world = selection->world;
        if (!prepare_editor_spline(preview.route, a_path, preview.world).has_value())
        {
            return;
        }
    }
    if (preview.travel && !preview.running && preview.seconds == preview.evaluatedSeconds)
    {
        return;
    }
    const double next = preview.seconds + (preview.running ? ImGui::GetIO().DeltaTime : 0.0);
    auto result = preview.route.travel(preview.seconds, next);
    if (!result.has_value())
    {
        preview = {};
        return;
    }
    preview.travel = result.take_value();
    const auto &travel = *preview.travel;
    preview.seconds = travel.isFinished ? travel.duration : next;
    preview.evaluatedSeconds = preview.seconds;
    preview.running = preview.running && !travel.isFinished;
    // 越えた点が複数あれば、登録順によらず最後に通過した名前を表示する
    const SplineMarker *last = nullptr;
    for (const auto &marker : a_path.motion.markers)
    {
        if (travel.crossings(marker.distance) == 0)
        {
            continue;
        }
        const auto order = [&](float a_distance)
        { return a_distance <= travel.distance ? a_distance : a_distance - travel.length; };
        if (!last || order(marker.distance) > order(last->distance))
        {
            last = &marker;
        }
    }
    if (last)
    {
        preview.lastMarker = last->name;
    }
}

const SceneSplineDescriptor *sync_spline_selection(const SceneObjectDescriptor *a_object, std::uint64_t a_revision,
                                                   EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    auto &edit = a_state.spline;
    const bool same = a_object && a_object->spline && a_object->objectId == edit.objectId;
    if (edit.draft && (!same || edit.revision != a_revision))
    {
        finish_scene_gizmo(a_state, a_actions, EditorActionKind::CancelTransformEdit);
    }
    if (!same)
    {
        edit = {};
    }
    else if (edit.revision != a_revision)
    {
        edit.preview = {};
        edit.motionError.clear();
    }
    if (!a_object || !a_object->spline)
    {
        return nullptr;
    }
    const auto &path = *a_object->spline;
    edit.objectId = a_object->objectId;
    edit.revision = a_revision;
    edit.index = (std::min)(edit.index, path.points.size() - 1);
    if (!edit.has_handle(path, edit.handle))
    {
        edit.handle = Handle::Point;
    }
    return &path;
}

namespace
{
/// @brief 再生時計だけを変更する。終点で停止した後の再生は先頭から始める
void draw_spline_preview(const EditorUiContext &a_context, EditorUiState::SplineEdit::Preview &a_preview)
{
    if (!a_preview.travel)
    {
        return;
    }
    const auto &travel = *a_preview.travel;
    ImGui::SeparatorText(a_context.text("Movement preview", "移動プレビュー"));
    const EditorDisabledScope stationary(travel.duration == 0);
    const auto *play = a_preview.running ? a_context.text("Pause###SplinePlay", "一時停止###SplinePlay")
                                         : a_context.text("Play###SplinePlay", "再生###SplinePlay");
    if (ImGui::Button(play))
    {
        if (travel.isFinished)
        {
            a_preview.seconds = 0;
            a_preview.lastMarker.clear();
        }
        a_preview.running = !a_preview.running;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Stop###SplineStop", "停止###SplineStop")))
    {
        a_preview.seconds = 0;
        a_preview.running = false;
        a_preview.lastMarker.clear();
    }
    ImGui::SameLine();
    ImGui::Text("%.2f / %.2f m", travel.distance, travel.length);
    const double time = a_preview.route.motion().loop && travel.duration > 0
                            ? std::fmod(a_preview.seconds, travel.duration)
                            : a_preview.seconds;
    float fraction = travel.duration > 0 ? static_cast<float>(time / travel.duration) : 0.0f;
    char label[80]{};
    std::snprintf(label, sizeof(label), "%.2f / %.2f s", time, travel.duration);
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::SliderFloat("##SplineTime", &fraction, 0, 1, label, ImGuiSliderFlags_NoInput))
    {
        // ループ経路でも右端をドラッグしたまま終点直前を確認できるようにする
        if (fraction == 1.0f && a_preview.route.motion().loop)
        {
            fraction = std::nextafter(1.0f, 0.0f);
        }
        a_preview.seconds = travel.duration * fraction;
        a_preview.running = false;
        a_preview.lastMarker.clear();
    }
    if (!a_preview.lastMarker.empty())
    {
        ImGui::Text(a_context.text("Passed  %s", "通過  %s"), a_preview.lastMarker.c_str());
    }
}

/// @brief 名前・距離・削除を確定したときだけ配列を複写する。追加位置はプレビューの現在地
[[nodiscard]] std::optional<SplineMotion> edit_markers(const EditorUiContext &a_context, const SplineMotion &a_motion,
                                                       const std::optional<SplineTravel> &a_travel)
{
    ImGui::SeparatorText(a_context.text("Distance markers", "距離マーカー"));
    if (ImGui::Button(a_context.text("Add marker###SplineAddMarker", "マーカーを追加###SplineAddMarker")))
    {
        auto next = a_motion;
        std::string name;
        std::size_t number = next.markers.size();
        do
        {
            name = "Marker" + std::to_string(++number);
        } while (std::ranges::find(next.markers, name, &SplineMarker::name) != next.markers.end());
        next.markers.push_back({std::move(name), a_travel ? static_cast<float>(a_travel->distance) : 0.0f});
        return next;
    }
    for (std::size_t i = 0; i < a_motion.markers.size(); ++i)
    {
        const auto &marker = a_motion.markers[i];
        const EditorIdScope scope(std::to_string(i).c_str());
        std::array<char, SplineMarker::k_maxNameBytes + 1> name{};
        std::copy_n(marker.name.data(), (std::min)(marker.name.size(), name.size() - 1), name.data());
        draw_inspector_field_label(a_context.text("Name", "名前"));
        ImGui::SetNextItemWidth(-ImGui::GetFrameHeight() - ImGui::GetStyle().ItemSpacing.x);
        if (ImGui::InputText("##MarkerName", name.data(), name.size(), ImGuiInputTextFlags_EnterReturnsTrue))
        {
            auto next = a_motion;
            next.markers[i].name = name.data();
            return next;
        }
        ImGui::SameLine();
        if (ImGui::Button("x###RemoveMarker", {ImGui::GetFrameHeight(), 0}))
        {
            auto next = a_motion;
            next.markers.erase(next.markers.begin() + i);
            return next;
        }
        float distance = marker.distance;
        if (edit_inspector_scalar(a_context.text("Distance (m)", "距離 (m)"), "##MarkerDistance", distance))
        {
            auto next = a_motion;
            next.markers[i].distance = distance;
            return next;
        }
        if (a_travel && marker.distance > a_travel->length)
        {
            ImGui::TextDisabled("%s", a_context.text("Beyond the end", "終点より先のため無効"));
        }
    }
    return std::nullopt;
}
} // namespace

void draw_spline_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                           EditorUiState &a_state, std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    auto &edit = a_state.spline;
    const auto &path = edit.draft ? *edit.draft : *a_object.spline;
    const EditorIdScope objectId(a_object.objectId.c_str());
    const EditorDisabledScope disabled(!a_canEdit || !a_state.gizmoObjectId.empty());
    bool closed = path.isClosed;
    bool changed = ImGui::Checkbox(a_context.text("Closed###SplineLoop", "閉路###SplineLoop"), &closed);
    ImGui::SameLine();
    ImGui::Checkbox(a_context.text("Edit points###SplineEdit", "制御点を編集###SplineEdit"), &edit.editPoints);

    draw_inspector_field_label(a_context.text("Point", "制御点"));
    char label[64]{};
    std::snprintf(label, sizeof(label), "%zu / %zu", edit.index + 1, path.points.size());
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##SplinePoint", label))
    {
        for (std::size_t i = 0; i < path.points.size(); ++i)
        {
            std::snprintf(label, sizeof(label), "%zu", i + 1);
            if (ImGui::Selectable(label, i == edit.index))
            {
                edit.index = i;
                edit.handle = Handle::Point;
            }
            if (i == edit.index)
            {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    const bool append = ImGui::Button(a_context.text("Add###SplineAdd", "追加###SplineAdd"));
    ImGui::SameLine();
    bool insert = false;
    {
        const EditorDisabledScope noSegment(!closed && edit.index + 1 == path.points.size());
        insert = ImGui::Button(a_context.text("Insert after###SplineInsert", "次に挿入###SplineInsert"));
    }
    ImGui::SameLine();
    bool remove = false;
    {
        const EditorDisabledScope minimum(path.points.size() <= 2);
        remove = ImGui::Button(a_context.text("Delete###SplineDelete", "削除###SplineDelete"));
    }

    auto point = path.points[edit.index];
    int mode = static_cast<int>(point.interpolation);
    const char *modes[]{a_context.text("Linear", "直線"), "Hermite", "Bezier"};
    draw_inspector_field_label(a_context.text("Outgoing", "次の区間"));
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::Combo("##SplineMode", &mode, modes, 3))
    {
        point.interpolation = static_cast<math::SplineInterpolation>(mode);
        changed = true;
    }
    changed = edit_inspector_vector(a_context.text("Position", "位置"), "##SplinePosition", point.position) || changed;
    changed = edit_inspector_vector(a_context.text("In tangent", "入接線"), "##SplineIn", point.inTangent) || changed;
    changed =
        edit_inspector_vector(a_context.text("Out tangent", "出接線"), "##SplineOut", point.outTangent) || changed;
    if (closed || edit.index + 1 < path.points.size())
    {
        changed =
            edit_inspector_scalar(a_context.text("Speed (m/s)", "区間速度 (m/s)"), "##SplineSpeed", point.speed) ||
            changed;
    }
    bool loop = path.motion.loop;
    changed = ImGui::Checkbox(a_context.text("Loop###SplineRepeat", "ループ###SplineRepeat"), &loop) || changed;
    draw_spline_preview(a_context, edit.preview);
    auto motion = edit_markers(a_context, path.motion, edit.preview.travel);
    if (!edit.motionError.empty())
    {
        ImGui::TextWrapped("%s", edit.motionError.c_str());
    }
    if (!a_canEdit || (!changed && !append && !insert && !remove && !motion))
    {
        return;
    }
    if (!point.has_valid_speed() || (motion && !motion->is_valid()))
    {
        edit.motionError = a_context.text("Use a positive speed, unique marker names and non-negative distances.",
                                          "速度は正の値、名前は重複なし、距離は 0 以上で指定してください");
        return;
    }
    edit.motionError.clear();

    // 配列を複写するのは入力が確定したときだけ。挿入による接線変更も同じ Undo に含める
    auto next = path;
    if (motion)
    {
        next.motion = std::move(*motion);
    }
    next.motion.loop = loop;
    next.isClosed = closed;
    next.points[edit.index] = point;
    if (append)
    {
        auto last = next.points.back();
        auto step = last.position - next.points[next.points.size() - 2].position;
        if (step == math::float3{})
        {
            step = {1.0f, 0.0f, 0.0f};
        }
        last.position = last.position + step;
        edit.index = next.points.size();
        next.points.push_back(last);
    }
    else if (insert)
    {
        split_segment(next, edit.index);
        ++edit.index;
    }
    else if (remove)
    {
        next.points.erase(next.points.begin() + edit.index);
        edit.index = (std::min)(edit.index, next.points.size() - 1);
    }
    edit.handle = Handle::Point;
    emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
    a_actions.back().componentValues = std::move(next);
}
} // namespace cue

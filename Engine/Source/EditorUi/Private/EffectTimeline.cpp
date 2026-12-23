#include "EffectPanels.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>

#include <imgui.h>

namespace cue
{
namespace
{
using effectInput = EditorUiState::EffectEditorInput;
constexpr float k_previewFps = 60.0f;

/// @brief 親の遅延を合算し、絶対時刻で親子のバーを揃える
[[nodiscard]] float parent_delay(std::span<const EffectEmitterDesc> a_nodes, const EffectEmitterDesc &a_node)
{
    float delay = 0.0f;
    auto parent = a_node.node.parentId;
    for (std::size_t depth = 0; parent && depth < a_nodes.size(); ++depth)
    {
        const auto it = std::ranges::find_if(a_nodes, [&](const auto &a_item) { return a_item.node.id == parent; });
        if (it == a_nodes.end())
        {
            break;
        }
        delay += it->playback.startDelay;
        parent = it->node.parentId;
    }
    return delay;
}

struct Duration final
{
    float end = 0.0f;
    bool hasLoop = false;
};

/// @brief 放出を持つのは粒子だけで、子 Effect や Light の Loop 周期は寿命で決まる
[[nodiscard]] float track_end(const EffectEmitterDesc &a_item)
{
    return a_item.node.kind == EffectNodeKind::Emitter ? effect_playback_end(a_item.playback, a_item.lifetime) :
                                              a_item.playback.startDelay + a_item.lifetime;
}

/// @brief Group 自身に寿命はない。単発放出が終わった後の残存期間も含める
[[nodiscard]] Duration duration(std::span<const EffectEmitterDesc> a_nodes)
{
    Duration result;
    for (const auto end : effect_event_windows(a_nodes))
    {
        if (std::isfinite(end))
        {
            result.end = (std::max)(result.end, end);
        }
    }
    for (const auto &node : a_nodes)
    {
        if (node.node.kind != EffectNodeKind::Group)
        {
            result.end = (std::max)(result.end, parent_delay(a_nodes, node) + track_end(node));
            result.hasLoop |= node.playback.isLooping;
        }
    }
    if (result.end <= 0.0f)
    {
        result.end = 1.0f;
    }
    return result;
}

/// @brief 整数 Frame の丸めはユーザーが Frame 表示を選択したときだけ行う
[[nodiscard]] float snapped_time(float a_time, bool a_showFrames)
{
    return a_showFrames ? std::round(a_time * k_previewFps) / k_previewFps : a_time;
}

/// @brief 先頭フレームを含めて復元できるよう、Seek と停止を区別する
void seek(effectInput &a_input, double a_time)
{
    a_input.isPlaying = false;
    a_input.hasStarted = true;
    a_input.preview.ageSeconds = (std::max)(a_time, 0.0);
    ++a_input.preview.playbackKey;
}

/// @brief 再生中の Loop は Emitter 固有の周期とは独立して、指定区間を繰り返す
void draw_controls(const EditorUiContext &a_context, effectInput &a_input, Duration a_duration)
{
    auto &elapsed = a_input.preview.ageSeconds;
    const auto *play = a_input.isPlaying ? a_context.text("Pause###EffectPlay", "一時停止###EffectPlay")
                                         : a_context.text("Play###EffectPlay", "再生###EffectPlay");
    if (ImGui::Button(play))
    {
        a_input.isPlaying = !a_input.isPlaying;
        if (a_input.isPlaying && !a_duration.hasLoop && elapsed >= a_duration.end)
        {
            elapsed = 0.0;
            ++a_input.preview.playbackKey;
        }
        a_input.hasStarted = true;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Stop###EffectStop", "停止###EffectStop")))
    {
        seek(a_input, 0.0);
        a_input.hasStarted = false;
        a_input.timelineRange = 0.0f;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Restart###EffectRestart", "先頭から###EffectRestart")))
    {
        elapsed = 0.0;
        ++a_input.preview.playbackKey;
        a_input.isPlaying = true;
        a_input.hasStarted = true;
        a_input.timelineRange = 0.0f;
    }
    ImGui::SameLine();
    if (ImGui::Button("-1f###EffectPrevFrame"))
    {
        seek(a_input, elapsed - 1.0 / k_previewFps);
    }
    ImGui::SameLine();
    if (ImGui::Button("+1f###EffectNextFrame"))
    {
        const auto next = elapsed + 1.0 / k_previewFps;
        seek(a_input, a_duration.hasLoop ? next : (std::min)(next, double(a_duration.end)));
    }
    ImGui::SameLine();
    ImGui::Checkbox(a_context.text("Loop###EffectRepeat", "ループ###EffectRepeat"), &a_input.isLoopingPreview);
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Time###EffectTimeOptions", "時間###EffectTimeOptions")))
    {
        ImGui::OpenPopup("EffectTimePopup");
    }
    if (ImGui::BeginPopup("EffectTimePopup"))
    {
        EditorPopupScope popup;
        ImGui::Checkbox(a_context.text("Frames (60 fps)", "フレーム表示 (60 fps)"), &a_input.showFrames);
        ImGui::SliderFloat(a_context.text("Speed", "速度"), &a_input.playbackSpeed, 0.1f, 4.0f, "%.2fx",
                           ImGuiSliderFlags_AlwaysClamp);
        const auto cap = (std::max)(a_input.timelineRange, a_duration.end);
        ImGui::SliderFloat(a_context.text("Loop start", "ループ開始"), &a_input.loopStart, 0.0f, cap, "%.3f s",
                           ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat(a_context.text("Loop end (0 = auto)", "ループ終了 (0 = 自動)"), &a_input.loopEnd,
                           0.0f, cap, "%.3f s", ImGuiSliderFlags_AlwaysClamp);
        if (a_input.loopStart >= (a_input.loopEnd > 0.0f ? a_input.loopEnd : a_duration.end))
        {
            ImGui::TextUnformatted(a_context.text("Invalid range. Using the entire effect.",
                                                   "範囲が無効のため全体を再生します"));
        }
    }
    ImGui::SameLine();
    if (a_input.showFrames)
    {
        ImGui::Text("%.0f f", elapsed * k_previewFps);
    }
    else
    {
        ImGui::Text("%.3f s", elapsed);
    }
}

/// @brief 目盛とバーの幅を統一し、Drag の開始時点からの差分を実時間に戻す
struct TimeAxis final
{
    float width;
    float end;

    /// @brief 左端からの距離に変換する
    [[nodiscard]] float pixels(double a_seconds) const noexcept
    {
        return static_cast<float>(std::clamp(a_seconds / end, 0.0, 1.0)) * width;
    }
};

/// @brief 目盛をクリックした位置で一時停止し、Drag 中は先頭からの時刻で毎回復元する
void draw_ruler(effectInput &a_input, const TimeAxis &a_axis)
{
    const auto start = ImGui::GetCursorScreenPos();
    const auto height = ImGui::GetFrameHeight();
    ImGui::InvisibleButton("##EffectTime", {a_axis.width, height});
    if (ImGui::IsItemActive())
    {
        const auto t = (ImGui::GetIO().MousePos.x - start.x) * a_axis.end / a_axis.width;
        seek(a_input, std::clamp(snapped_time(t, a_input.showFrames), 0.0f, a_axis.end));
    }
    auto *draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(start, ImGui::GetItemRectMax(), ImGui::GetColorU32(ImGuiCol_FrameBg), 3.0f);
    const int marks = std::clamp(static_cast<int>(a_axis.width / 80.0f), 1, 12);
    for (int mark = 0; mark < marks; ++mark)
    {
        const auto t = a_axis.end * static_cast<float>(mark) / static_cast<float>(marks);
        const auto x = start.x + a_axis.pixels(t);
        char label[32]{};
        std::snprintf(label, sizeof(label), a_input.showFrames ? "%.0f f" : "%.2f s",
                      a_input.showFrames ? t * k_previewFps : t);
        draw->AddText({x + 4.0f, start.y + 1.0f}, ImGui::GetColorU32(ImGuiCol_Text), label);
        draw->AddLine({x, start.y}, {x, start.y + height}, ImGui::GetColorU32(ImGuiCol_Border));
    }
    const float x = start.x + a_axis.pixels(a_input.preview.ageSeconds);
    draw->AddTriangleFilled({x - 5.0f, start.y}, {x + 5.0f, start.y}, {x, start.y + height},
                            IM_COL32(255, 187, 83, 255));
}

/// @brief ドラッグ開始位置で移動、長さ変更、空白の Seek を選ぶ
void draw_track(const EditorUiContext &a_context, effectInput &a_input, std::size_t a_index, const TimeAxis &a_axis)
{
    auto &item = a_input.preview.emitters[a_index];
    auto &playback = item.playback;
    const auto offset = parent_delay(a_input.preview.emitters, item);
    const auto pos = ImGui::GetCursorScreenPos();
    const float height = ImGui::GetTextLineHeight() + 5.0f;
    ImGui::InvisibleButton("##Bar", {a_axis.width, height});
    const auto start = pos.x + a_axis.pixels(offset + playback.startDelay);
    const bool group = item.node.kind == EffectNodeKind::Group;
    const float end = group ? start + 6.0f : pos.x + a_axis.pixels(offset + track_end(item));
    const bool repeatingEmitter = playback.isLooping && item.node.kind == EffectNodeKind::Emitter;
    const auto mouseX = ImGui::GetIO().MousePos.x;
    const bool canEdit = a_context.canManageAssets && mouseX >= start - 2.0f && mouseX <= end + 3.0f;
    if (ImGui::IsItemActivated())
    {
        a_input.selectedEmitter = a_index;
        a_input.isScrubbing = !canEdit;
        a_input.isDraggingEnd = !group && mouseX >= (std::max)(start + 2.0f, end - 6.0f);
        a_input.dragTime = !a_input.isDraggingEnd ? playback.startDelay :
                           repeatingEmitter ? playback.emissionDuration : item.lifetime;
        a_input.dragRange = a_axis.end;
    }
    if (ImGui::IsItemActive())
    {
        if (a_input.isScrubbing)
        {
            const auto time = (mouseX - pos.x) * a_axis.end / a_axis.width;
            seek(a_input, std::clamp(snapped_time(time, a_input.showFrames), 0.0f, a_axis.end));
        }
        else if (a_context.canManageAssets && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        {
            const float delta = ImGui::GetMouseDragDelta().x / a_axis.width * a_input.dragRange;
            const auto time = snapped_time(a_input.dragTime + delta, a_input.showFrames);
            if (!a_input.isDraggingEnd)
            {
                playback.startDelay = std::clamp(time, 0.0f, k_maxEffectPlaybackTime);
            }
            else if (repeatingEmitter)
            {
                const auto minimum = playback.emissionRate == 0 ? k_minEffectLoopPeriod :
                                     1.0f / static_cast<float>(playback.emissionRate);
                playback.emissionDuration = std::clamp(time, minimum, k_maxEffectPlaybackTime);
            }
            else
            {
                item.lifetime = std::clamp(time, 0.01f, k_maxEffectLifetime);
            }
        }
    }
    if (ImGui::IsItemHovered() && canEdit)
    {
        ImGui::SetMouseCursor(!group && mouseX >= end - 6.0f ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_ResizeAll);
        ImGui::SetTooltip("%s  %.3f s", item.name.c_str(), offset + playback.startDelay);
    }
    auto *draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(pos, ImGui::GetItemRectMax(), true);
    draw->AddRectFilled(pos, ImGui::GetItemRectMax(), ImGui::GetColorU32(ImGuiCol_FrameBg, 0.45f));
    const auto color = item.node.kind == EffectNodeKind::PointLight || item.node.kind == EffectNodeKind::SpotLight ?
                       IM_COL32(234, 172, 73, 255) : item.node.kind == EffectNodeKind::Audio ? IM_COL32(195, 122, 209, 255) :
                       group ? IM_COL32(211, 216, 221, 255) : IM_COL32(61, 166, 194, 255);
    const auto right = (std::max)(start + 3.0f, end);
    draw->AddRectFilled({start, pos.y + 2.0f}, {right, pos.y + height - 2.0f},
                        item.node.isEnabled ? color : ImGui::GetColorU32(ImGuiCol_TextDisabled), 3.0f);
    if (!group)
    {
        const auto y = pos.y + height - 3.0f;
        const auto emission = pos.x + a_axis.pixels(offset + playback.startDelay + playback.emissionDuration);
        draw->AddLine({start, y}, {emission, y}, IM_COL32(255, 255, 255, 190), 2.0f);
        draw->AddLine({right - 3.0f, pos.y + 4.0f}, {right - 3.0f, y - 1.0f}, IM_COL32(0, 0, 0, 155), 2.0f);
    }
    const auto cursor = pos.x + a_axis.pixels(a_input.preview.ageSeconds);
    draw->AddLine({cursor, pos.y}, {cursor, pos.y + height}, IM_COL32(255, 187, 83, 255), 2.0f);
    draw->PopClipRect();
}
} // namespace

void advance_effect_preview(EditorUiState::EffectEditorInput &a_input)
{
    const auto span = duration(a_input.preview.emitters);
    auto &age = a_input.preview.ageSeconds;
    auto &range = a_input.timelineRange;
    // 試聴には実際に区間を折り返した Frame だけ境界を渡し、通常の Seek と区別する
    a_input.preview.audioLoopStart = 0.0;
    a_input.preview.audioLoopEnd = 0.0;
    const auto delta = ImGui::GetIO().DeltaTime;
    if (a_input.isPlaying && std::isfinite(delta) && delta > 0.0f)
    {
        age += delta * a_input.playbackSpeed;
    }
    if (a_input.isPlaying && a_input.isLoopingPreview)
    {
        auto start = a_input.loopStart;
        auto end = a_input.loopEnd > 0.0f ? a_input.loopEnd : span.end;
        if (start >= end)
        {
            start = 0.0f;
            end = span.end;
        }
        if (age >= end)
        {
            a_input.preview.audioLoopStart = start;
            a_input.preview.audioLoopEnd = end;
            age = start + std::fmod(age - start, double(end - start));
            ++a_input.preview.playbackKey;
        }
    }
    else if (!span.hasLoop && age >= span.end)
    {
        age = span.end;
        a_input.isPlaying = false;
    }
    // 発生器固有の Loop では他の単発を再発火させず、表示範囲だけを拡げる
    range = span.hasLoop ? (std::max)(span.end, range) : span.end;
    if (age > range)
    {
        range *= static_cast<float>(std::exp2(std::ceil(std::log2(age / range))));
    }
    a_input.preview.hasParticles = a_input.hasStarted && (age < span.end || span.hasLoop);
}

void draw_effect_timeline(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input)
{
    const auto span = duration(a_input.preview.emitters);
    draw_controls(a_context, a_input, span);
    const auto width = ImGui::GetContentRegionAvail().x;
    const auto label = (std::min)(width * 0.28f, ImGui::GetFontSize() * 10.0f);
    const TimeAxis axis{(std::max)(1.0f, width - label - ImGui::GetStyle().ItemSpacing.x),
                        (std::max)(span.end, a_input.timelineRange)};
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(a_context.text("Track", "トラック"));
    ImGui::SameLine(label + ImGui::GetStyle().WindowPadding.x + ImGui::GetStyle().ItemSpacing.x);
    draw_ruler(a_input, axis);
    for (std::size_t index = 0; index < a_input.preview.emitters.size(); ++index)
    {
        const auto &item = a_input.preview.emitters[index];
        const EditorIdScope row(std::to_string(index).c_str());
        const auto pos = ImGui::GetCursorScreenPos();
        if (ImGui::Selectable("##Track", index == a_input.selectedEmitter, 0, {label, ImGui::GetTextLineHeight() + 5.0f}))
        {
            a_input.selectedEmitter = index;
        }
        auto *draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(pos, ImGui::GetItemRectMax(), true);
        draw->AddText({pos.x, pos.y + 2.0f}, ImGui::GetColorU32(ImGuiCol_Text), item.name.c_str());
        draw->PopClipRect();
        ImGui::SameLine();
        draw_track(a_context, a_input, index, axis);
    }
}
} // namespace cue

#include "AnimationStateEditor.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#include <imgui.h>

#include <Foundation/PropertyMetadata.h>

#include "EditorUiPanels.h"

namespace cue
{
namespace
{
/// @brief 再生速度は実行時の入力で、Scene に保存する遷移設定とは分離する
constexpr PropertyMetadata k_speedParameter{"Speed", PropertyValueKind::Number, {true, false}};

/// @brief 歩行系の先頭 3 ノードは役割、追加ノードは割り当てた Clip 名で識別する
[[nodiscard]] const char *state_label(const EditorUiContext &a_context, const AnimationLocomotion &a_graph,
                                      std::size_t a_index)
{
    if (a_index < a_graph.clips.size())
    {
        constexpr std::array k_names{"Idle", "Walk", "Run"};
        return k_names[a_index];
    }
    const auto clip = a_graph.state(a_index).clip;
    if (clip < a_context.selectedModelClips.size() && !a_context.selectedModelClips[clip].name.empty())
    {
        return a_context.selectedModelClips[clip].name.c_str();
    }
    return a_context.text("State", "状態");
}

/// @brief 双方向の矢印に加速時と減速時の条件を表示する。各ノードから対応する設定を選択する
void draw_nodes(const EditorUiContext &a_context, const AnimationLocomotion &a_graph, std::size_t &a_selected,
                std::size_t a_current, float a_runWeight)
{
    const auto unit = ImGui::GetTextLineHeightWithSpacing();
    const auto width = unit * 6.5f;
    const auto gap = unit * 5.0f;
    const auto height = unit * 3.0f;
    const auto accent = IM_COL32(87, 215, 181, 255);
    const auto neutral = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    if (ImGui::BeginChild("##MotionCanvas", {0, height + 2.8f * unit}, ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_HorizontalScrollbar))
    {
        auto *draw = ImGui::GetWindowDrawList();
        for (std::size_t index = 0; index < a_graph.clips.size() + a_graph.extraCount; ++index)
        {
            const auto state = a_graph.state(index);
            if (index > 0)
            {
                ImGui::SameLine(0.0f, gap);
                const auto right = ImGui::GetCursorScreenPos();
                const auto x = right.x - gap;
                const auto y = right.y + height * 0.5f;
                const auto color = index == a_current ? accent : neutral;
                draw->AddLine({x, y}, {right.x, y}, color, 2);
                draw->AddTriangleFilled({right.x, y}, {right.x - 7, y - 4}, {right.x - 7, y + 4}, color);
                draw->AddTriangleFilled({x, y}, {x + 7, y - 4}, {x + 7, y + 4}, color);
                char entry[40]{}, exit[40]{};
                std::snprintf(entry, sizeof(entry), ">= %.2f", state.enterSpeed);
                std::snprintf(exit, sizeof(exit), "< %.2f", state.enterSpeed * state.exitRatio);
                draw->AddText({x + 5, y - unit - 2}, color, entry);
                draw->AddText({x + 5, y + 3}, neutral, exit);
            }
            const auto position = ImGui::GetCursorScreenPos();
            ImGui::PushID(static_cast<int>(index));
            char label[112]{};
            std::snprintf(label, sizeof(label), "%s\nClip %u  %.2fs###Node",
                          state_label(a_context, a_graph, index), unsigned(state.clip), a_graph.transition(index));
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetColorU32(
                a_selected == index ? ImGuiCol_ButtonActive : ImGuiCol_FrameBg));
            if (ImGui::Button(label, {width, height}))
            {
                a_selected = index;
            }
            ImGui::PopStyleColor();
            ImGui::PopID();
            if (index == a_current)
            {
                draw->AddRect(position, {position.x + width, position.y + height}, accent, 4.0f);
            }
            const auto weight = a_graph.synchronizeStride && (a_current == 1 || a_current == 2)
                ? (index == 1 ? 1.0f - a_runWeight : index == 2 ? a_runWeight : 0.0f)
                : (index == a_current ? 1.0f : 0.0f);
            if (weight > 0.0f)
            {
                draw->AddLine({position.x, position.y + height + 4},
                              {position.x + width * weight, position.y + height + 4}, accent, 4.0f);
            }
        }
    }
    ImGui::EndChild();
}

/// @brief 選択している状態の条件と遷移時間を編集する。不正な順序は反映前にまとめて拒否する
void edit_state(const EditorUiContext &a_context, AnimationLocomotion &a_graph, std::size_t &a_index)
{
    auto state = a_graph.state(a_index);
    const bool extra = a_index >= a_graph.clips.size();
    const auto clips = a_context.selectedModelClips;
    const char *preview = state.clip < clips.size() ? clips[state.clip].name.c_str() : "(missing)";
    ImGui::SeparatorText(state_label(a_context, a_graph, a_index));
    if (ImGui::BeginCombo(a_context.text("Clip", "クリップ"), preview))
    {
        for (std::size_t index = 0; index < clips.size() && index <= (std::numeric_limits<std::uint16_t>::max)(); ++index)
        {
            ImGui::PushID(static_cast<int>(index));
            if (ImGui::Selectable(clips[index].name.c_str(), index == state.clip))
            {
                state.clip = static_cast<std::uint16_t>(index);
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (a_index > 0)
    {
        ImGui::DragFloat(a_context.text("Enter at (m/s)", "開始速度（m/s）"), &state.enterSpeed, 0.01f, 0.001f,
                         1.0e6f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat(a_context.text("Return below ratio", "復帰速度の比率"), &state.exitRatio, 0.01f,
                           1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    }
    bool custom = state.transitionSeconds >= 0.0f;
    if (ImGui::Checkbox(a_context.text("Override blend time", "遷移時間を個別指定"), &custom))
    {
        state.transitionSeconds = custom ? a_graph.blendSeconds : -1.0f;
    }
    if (custom)
    {
        ImGui::DragFloat(a_context.text("Blend into state (s)", "この状態への遷移（秒）"),
                         &state.transitionSeconds, 0.01f, 0.0f, 60.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    }
    if (extra)
    {
        const auto offset = a_index - a_graph.clips.size();
        a_graph.extraStates[offset] = state;
        if (ImGui::Button(a_context.text("Remove state", "状態を削除")))
        {
            for (auto i = offset + 1; i < a_graph.extraCount; ++i)
            {
                a_graph.extraStates[i - 1] = a_graph.extraStates[i];
            }
            a_graph.extraStates[--a_graph.extraCount] = {};
            --a_index;
        }
    }
    else
    {
        a_graph.clips[a_index] = state.clip;
        a_graph.transitions[a_index] = state.transitionSeconds;
        if (a_index != 0)
        {
            (a_index == 1 ? a_graph.walkSpeed : a_graph.runSpeed) = state.enterSpeed;
            a_graph.exitRatios[a_index - 1] = state.exitRatio;
        }
    }
    if (a_graph.extraCount < a_graph.extraStates.size() &&
        ImGui::Button(a_context.text("Add faster state", "高速側に状態を追加")))
    {
        a_index = a_graph.clips.size() + a_graph.extraCount;
        const auto last = a_graph.state(a_index - 1);
        a_graph.extraStates[a_graph.extraCount++] = {last.clip, last.enterSpeed + 1.0f};
    }
}

/// @brief Play 側から受け取った現在姿勢を、借用中の Object ID と対応付ける
[[nodiscard]] const AnimationPlaybackFrame *find_play_frame(const SceneRenderSnapshot *a_scene,
                                                            std::string_view a_object)
{
    if (a_scene)
    {
        const auto id = std::ranges::find(a_scene->objectIds, a_object);
        const auto index = static_cast<std::size_t>(id - a_scene->objectIds.begin());
        if (id != a_scene->objectIds.end() && index < a_scene->objects.size() && a_scene->objects[index].animation)
        {
            return &*a_scene->objects[index].animation;
        }
    }
    return nullptr;
}
} // namespace

void AnimationStateEditor::apply(SceneRenderSnapshot &a_snapshot) const noexcept
{
    const auto id = std::ranges::find(a_snapshot.objectIds, m_objectId);
    const auto index = static_cast<std::size_t>(id - a_snapshot.objectIds.begin());
    if (m_hasPreview && id != a_snapshot.objectIds.end() && index < a_snapshot.objects.size() &&
        a_snapshot.objects[index].meshId == m_player.mesh_id())
    {
        a_snapshot.objects[index].animation = m_player.animation();
    }
}

void AnimationStateEditor::draw(const SceneDocument &a_document, const EditorUiContext &a_context, bool &a_visible,
                                std::vector<EditorAction> &a_actions)
{
    m_hasPreview = false;
    if (!a_visible)
    {
        return;
    }
    ImGui::SetNextWindowSize({745.0f, 595.0f}, ImGuiCond_FirstUseEver);
    PanelScope window(a_context.text("Animation Editor###AnimationEditor", "アニメーションエディター###AnimationEditor"),
                      0, &a_visible);
    if (!a_visible || !window.is_visible())
    {
        return;
    }
    const auto &scene = a_context.playScene && a_context.isPlaying
        ? *a_context.playScene : a_document.scene().descriptor();
    const auto selected = a_context.playSelection.value_or(a_document.selected_object_id());
    const auto found = std::ranges::find(scene.objects, selected, &SceneObjectDescriptor::objectId);
    if (found != scene.objects.end() && found->mesh && found->mesh->controller)
    {
        draw_controller(a_document, *found, a_context, find_play_frame(a_context.playRender, selected), a_actions);
        return;
    }
    m_source.reset();
    m_previewController.reset();
    if (found == scene.objects.end() || !found->mesh || !found->mesh->locomotion)
    {
        ImGui::TextUnformatted(a_context.text("Select a model with a Controller or Locomotion.",
                                              "コントローラーか移動アニメーションのあるモデルを選択してください。"));
        return;
    }
    const auto &mesh = *found->mesh;
    auto graph = *mesh.locomotion;
    if (m_objectId != selected || m_player.mesh_id() != mesh.assetId)
    {
        m_selected = 0;
        m_speed = 0;
        m_graph.reset();
    }
    const auto count = graph.clips.size() + graph.extraCount;
    m_selected = (std::min)(m_selected, count - 1);
    const auto playing = a_context.isPlaying || a_context.isPlayBusy;
    ImGui::TextUnformatted(found->name.c_str());
    if (!playing)
    {
        if (ImGui::Button(m_paused ? a_context.text("Resume", "再開") : a_context.text("Pause", "一時停止")))
        {
            m_paused = !m_paused;
        }
        ImGui::SameLine();
        if (ImGui::Button(a_context.text("Restart", "先頭から")))
        {
            m_graph.reset();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-120);
        ImGui::SliderFloat(k_speedParameter.id.data(), &m_speed, 0, graph.state(count - 1).enterSpeed * 1.2f,
                           "%.3f m/s", ImGuiSliderFlags_AlwaysClamp);
        bool clipsAvailable = true;
        for (std::size_t i = 0; i < count; ++i)
        {
            clipsAvailable &= graph.state(i).clip < a_context.selectedModelClips.size();
        }
        if (!clipsAvailable)
        {
            ImGui::TextUnformatted(a_context.text("Assign the missing clip.", "未解決のクリップを割り当ててください。"));
        }
        else
        {
            // Editor のために別の遷移式を持たず、同じ Component を一つだけ切り離して再生する
            if (m_graph != graph || m_playback != mesh.animation)
            {
                auto assigned = m_player.set_mesh_id(mesh.assetId);
                if (!assigned.has_value() ||
                    !m_player.configure_locomotion(graph, mesh.animation ? mesh.animation->layers : nullptr,
                                                  mesh.animation ? mesh.animation->rig : nullptr).has_value())
                {
                    ImGui::TextUnformatted(a_context.text("Preview unavailable", "試験再生を開始できません。"));
                    return;
                }
                m_graph = graph;
                m_playback = mesh.animation;
                m_objectId = selected;
            }
            if (m_player.set_animation_speed(m_speed).has_value())
            {
                m_hasPreview = m_player.advance_animation(m_paused ? 0.0 : ImGui::GetIO().DeltaTime).has_value();
                if (!m_hasPreview)
                {
                    ImGui::TextUnformatted(a_context.text("Preview unavailable", "試験再生を開始できません。"));
                }
            }
        }
    }
    const auto preview = m_player.animation();
    const auto *frame = playing ? find_play_frame(a_context.playRender, selected) :
                       m_hasPreview && preview ? &*preview : nullptr;
    auto current = m_hasPreview ? m_player.locomotion_state() : count;
    if (frame && playing)
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            if (frame->playback.clip == graph.state(index).clip)
            {
                current = index;
                break;
            }
        }
        if (graph.synchronizeStride && current == 1 && frame->motion.runWeight >= 1.0f)
        {
            current = 2;
        }
    }
    draw_nodes(a_context, graph, m_selected, current, frame ? frame->motion.runWeight : 0.0f);
    if (frame)
    {
        const auto &playback = frame->playback;
        if (playback.fromClip && frame->elapsedSeconds < playback.transitionSeconds)
        {
            ImGui::Text("Clip %u -> %u", unsigned(*playback.fromClip), unsigned(playback.clip));
            ImGui::ProgressBar(static_cast<float>(frame->elapsedSeconds / playback.transitionSeconds));
        }
        else
        {
            ImGui::Text("Clip %u   %.2f s", unsigned(playback.clip), frame->elapsedSeconds);
        }
        if (graph.synchronizeStride && (current == 1 || current == 2))
        {
            ImGui::Text("Walk  %.1f%%     Run  %.1f%%", 100 * (1 - frame->motion.runWeight), 100 * frame->motion.runWeight);
        }
    }
    if (playing)
    {
        return;
    }
    edit_state(a_context, graph, m_selected);
    ImGui::SeparatorText("Blend Tree");
    ImGui::DragFloat(a_context.text("Default blend (s)", "既定の遷移（秒）"), &graph.blendSeconds, 0.01f,
                     0, 60, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::Checkbox(a_context.text("Sync Walk / Run", "歩行・走行の位相を同期"), &graph.synchronizeStride);
    if (graph.synchronizeStride)
    {
        ImGui::DragFloat2(a_context.text("Walk / Run weights", "歩行・走行の重み"), graph.blendWeights.data(),
                          0.01f, 0.01f, 100, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    }
    if (!is_valid_animation_locomotion(graph))
    {
        ImGui::TextUnformatted(a_context.text("Entry and return speeds must both increase.",
                                              "開始速度と復帰速度がそれぞれ昇順になるように設定してください。"));
    }
    else if (graph != *mesh.locomotion)
    {
        auto updated = mesh;
        updated.locomotion = graph;
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, selected);
        a_actions.back().componentValues = std::move(updated);
    }
}
} // namespace cue

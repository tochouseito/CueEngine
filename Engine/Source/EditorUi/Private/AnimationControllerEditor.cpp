#include "AnimationStateEditor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>

#include <RenderData/AnimationController.h>

#include "EditorUiPanels.h"

namespace cue
{
namespace
{
constexpr std::array k_kinds{"Float", "Int", "Bool", "Trigger"};

/// @brief 別モデルからの共有時には、基準 Clip と全ブレンド点の番号を検査する
bool clips_available(const AnimationController &a_controller, std::size_t a_count)
{
    return std::ranges::all_of(a_controller.states,
                               [a_count](const auto &a_state)
                               {
                                   return a_state.clip < a_count && std::ranges::all_of(
                                                                        a_state.points, [a_count](const auto &a_point)
                                                                        { return a_point.clip < a_count; });
                               });
}

/// @brief 別の Object に適用する際は Scene 内の定義を優先し、同一 ID を二重に列挙しない
void draw_controller_choices(const SceneDescriptor &a_scene, const SceneObjectDescriptor &a_object,
                             const EditorUiContext &a_context, std::vector<EditorAction> &a_actions)
{
    const auto &current = a_object.mesh->controller;
    const auto *none = a_context.text("None", "なし");
    draw_inspector_field_label(a_context.text("Controller", "コントローラー"));
    ImGui::SetNextItemWidth(-1);
    if (!ImGui::BeginCombo("##AnimationController", current ? current->name.c_str() : none))
    {
        return;
    }
    if (ImGui::Selectable(none, !current) && current)
    {
        emit_editor_action(a_actions, EditorActionKind::SetAnimationController, a_object.objectId);
    }
    std::vector<std::string_view> listed;
    const auto choice = [&](const std::shared_ptr<const AnimationController> &a_asset, std::string_view a_owner)
    {
        if (!a_asset || std::ranges::find(listed, a_asset->id) != listed.end())
        {
            return;
        }
        listed.push_back(a_asset->id);
        const bool isCurrent = current && current->id == a_asset->id;
        const bool compatible = clips_available(*a_asset, a_context.selectedModelClips.size());
        const EditorIdScope id(a_asset->id.c_str());
        const EditorDisabledScope disabled(!compatible);
        auto label = a_asset->name + "   /   " + std::string(a_owner);
        if (!compatible)
        {
            label += a_context.text(" (Missing clip)", "（クリップ不足）");
        }
        if (ImGui::Selectable((label + "###UseController").c_str(), isCurrent) && !isCurrent)
        {
            emit_editor_action(a_actions, EditorActionKind::SetAnimationController, a_object.objectId);
            a_actions.back().animationController = a_asset;
        }
    };
    for (const auto &object : a_scene.objects)
    {
        if (object.mesh)
        {
            choice(object.mesh->controller, object.name);
        }
    }
    for (const auto &asset : a_context.animationControllers)
    {
        if (asset)
        {
            choice(asset, asset->id);
        }
    }
    ImGui::EndCombo();
}

/// @brief 同じ Asset を使うオブジェクトの数を示し、共有定義への意図しない変更を防ぐ
std::size_t reference_count(const SceneDescriptor &a_scene, const AnimationController &a_graph)
{
    return std::ranges::count_if(
        a_scene.objects, [&](const auto &a_object)
        { return a_object.mesh && a_object.mesh->controller && a_object.mesh->controller->id == a_graph.id; });
}

/// @brief 途中の空欄を許し、重複名や空の名前はグラフの適用時に検出する
void edit_name(const char *a_label, std::string &a_name)
{
    std::array<char, 97> input{};
    a_name.copy(input.data(), input.size() - 1);
    if (ImGui::InputText(a_label, input.data(), input.size()))
    {
        a_name = input.data();
    }
}

/// @brief 削除後にも既存名と衝突しない状態名またはパラメーター名を割り当てる
template <class T> std::string free_name(const std::vector<T> &a_list, const char *a_prefix)
{
    for (unsigned i = 1;; ++i)
    {
        auto name = a_prefix + std::to_string(i);
        if (std::ranges::find(a_list, name, &T::name) == a_list.end())
        {
            return name;
        }
    }
}

/// @brief Clip の表示名が重複しても番号で区別し、モデルの差し替えで消えた番号を修復可能にする
void edit_clip(const EditorUiContext &a_context, const char *a_label, std::uint16_t &a_clip)
{
    const auto clips = a_context.selectedModelClips;
    const auto *selected = a_clip < clips.size() ? clips[a_clip].name.c_str() : a_context.text("Missing", "未解決");
    if (!ImGui::BeginCombo(a_label, selected))
    {
        return;
    }
    for (std::size_t i = 0; i < clips.size() && i <= (std::numeric_limits<std::uint16_t>::max)(); ++i)
    {
        const auto label = std::to_string(i) + "   " + clips[i].name;
        if (ImGui::Selectable(label.c_str(), i == a_clip))
        {
            a_clip = static_cast<std::uint16_t>(i);
        }
    }
    ImGui::EndCombo();
}

/// @brief 設定値と試験入力の双方で整数の精度と真偽値の範囲を維持する
bool edit_value(const char *a_id, AnimationParameterKind a_kind, double &a_value)
{
    if (a_kind == AnimationParameterKind::Float)
    {
        float number = static_cast<float>(a_value);
        if (ImGui::DragFloat(a_id, &number, 0.01f))
        {
            a_value = number;
            return true;
        }
    }
    else if (a_kind == AnimationParameterKind::Int)
    {
        int number = static_cast<int>(a_value);
        if (ImGui::InputInt(a_id, &number, 0))
        {
            a_value = number;
            return true;
        }
    }
    else
    {
        bool enabled = a_value != 0;
        if (ImGui::Checkbox(a_id, &enabled))
        {
            a_value = enabled ? 1.0 : 0.0;
            return true;
        }
    }
    return false;
}

/// @brief 条件やブレンド軸に使われているパラメーターは、先に参照を外すまで削除しない
bool is_referenced(const AnimationController &a_graph, std::size_t a_index)
{
    return std::ranges::any_of(a_graph.states,
                               [&](const auto &a_state)
                               {
                                   return !a_state.points.empty() &&
                                          (a_state.xParameter == a_index || a_state.yParameter == a_index);
                               }) ||
           std::ranges::any_of(a_graph.transitions,
                               [&](const auto &a_edge)
                               {
                                   return std::ranges::any_of(a_edge.conditions, [&](const auto &a_test)
                                                              { return a_test.parameter == a_index; });
                               });
}

/// @brief 配列を詰めるときは既存の条件と二軸が同じ値を指し続けるよう修正する
void erase_parameter(AnimationController &a_graph, std::size_t a_index)
{
    a_graph.parameters.erase(a_graph.parameters.begin() + a_index);
    for (auto &state : a_graph.states)
    {
        if (!state.points.empty())
        {
            if (state.xParameter > a_index)
            {
                --state.xParameter;
            }
            if (state.yParameter > a_index)
            {
                --state.yParameter;
            }
        }
    }
    for (auto &edge : a_graph.transitions)
    {
        for (auto &condition : edge.conditions)
        {
            if (condition.parameter > a_index)
            {
                --condition.parameter;
            }
        }
    }
}

/// @brief パラメーターは名前で Script に公開される。Trigger は試験時だけ発火させる
void draw_parameters(const EditorUiContext &a_context, AnimationController &a_graph)
{
    auto &parameters = a_graph.parameters;
    {
        const EditorDisabledScope full(parameters.size() >= k_maxAnimationParameters);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
        if (ImGui::BeginCombo("##AddParameter", a_context.text("+ Parameter", "＋ パラメーター")))
        {
            for (unsigned i = 0; i < k_kinds.size(); ++i)
            {
                if (ImGui::Selectable(k_kinds[i]))
                {
                    parameters.push_back({free_name(parameters, k_kinds[i]), static_cast<AnimationParameterKind>(i)});
                }
            }
            ImGui::EndCombo();
        }
    }
    const float unit = ImGui::GetFontSize();
    for (std::size_t i = 0; i < parameters.size(); ++i)
    {
        auto &item = parameters[i];
        const EditorIdScope id(("Parameter" + std::to_string(i)).c_str());
        ImGui::SetNextItemWidth(unit * 11);
        edit_name("##Name", item.name);
        ImGui::SameLine();
        ImGui::TextUnformatted(k_kinds[unsigned(item.kind)]);
        if (item.kind != AnimationParameterKind::Trigger)
        {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(unit * 7);
            edit_value(a_context.text("Default", "初期値"), item.kind, item.initial);
        }
        ImGui::SameLine();
        const EditorDisabledScope locked(is_referenced(a_graph, i));
        if (ImGui::SmallButton(a_context.text("Remove", "削除")))
        {
            erase_parameter(a_graph, i);
            break;
        }
    }
}

/// @brief 状態の削除に伴い出入りする遷移を消し、残る開始状態と遷移先の番号を詰める
void remove_state(AnimationController &a_graph, std::size_t a_index)
{
    a_graph.states.erase(a_graph.states.begin() + a_index);
    std::erase_if(a_graph.transitions,
                  [a_index](const auto &a_edge) { return a_edge.from == a_index || a_edge.to == a_index; });
    for (auto &edge : a_graph.transitions)
    {
        if (edge.from > a_index)
        {
            --edge.from;
        }
        if (edge.to > a_index)
        {
            --edge.to;
        }
    }
    if (a_graph.entry == a_index)
    {
        a_graph.entry = 0;
    }
    else if (a_graph.entry > a_index)
    {
        --a_graph.entry;
    }
}

/// @brief 遷移の矢印と開始状態、実行中の状態を重ね、ノード間のドラッグで遷移を追加する
void draw_state_graph(const EditorUiContext &a_context, AnimationController &a_graph, std::size_t &a_selected,
                      std::size_t a_playing, bool a_readOnly)
{
    constexpr auto k_highlight = IM_COL32(87, 215, 181, 255);
    constexpr auto k_arrow = IM_COL32(247, 187, 88, 255);
    const auto unit = ImGui::GetFrameHeightWithSpacing();
    const auto width = unit * 8;
    const auto height = unit * 2;
    const auto cols = (std::max)(2, int(ImGui::GetContentRegionAvail().x / (width + unit * 2)));
    if (ImGui::BeginChild("##ControllerStates", {0, unit * 7}, ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_HorizontalScrollbar))
    {
        const auto origin = ImGui::GetCursorScreenPos();
        auto *draw = ImGui::GetWindowDrawList();
        const auto position = [&](std::size_t a_index)
        {
            return ImVec2{origin.x + unit * (0.25f + 10 * (a_index % cols)),
                          origin.y + unit * (0.25f + 3.5f * (a_index / cols))};
        };
        for (const auto &edge : a_graph.transitions)
        {
            const auto start = position(edge.from);
            const auto end = position(edge.to);
            const auto color = edge.from == a_selected ? k_arrow : ImGui::GetColorU32(ImGuiCol_TextDisabled);
            if (start.y == end.y)
            {
                const bool forward = start.x < end.x;
                const float dx = forward ? 1.0f : -1.0f;
                const float y = end.y + height * (forward ? 0.35f : 0.65f);
                const float x = end.x + (forward ? 0 : width);
                draw->AddLine({start.x + (forward ? width : 0), y}, {x, y}, color, 2);
                draw->AddTriangleFilled({x, y}, {x - dx * 8, y - 4}, {x - dx * 8, y + 4}, color);
            }
            else
            {
                const bool forward = start.y < end.y;
                const float dy = forward ? 1.0f : -1.0f;
                const float offset = width * (forward ? 0.35f : 0.65f);
                const float x = end.x + offset;
                const float y = end.y + (forward ? 0 : height);
                const float startY = start.y + (forward ? height : 0);
                draw->AddBezierCubic({start.x + offset, startY}, {start.x + offset, startY + unit * dy},
                                     {x, y - unit * dy}, {x, y}, color, 2.0f);
                draw->AddTriangleFilled({x, y}, {x - 4, y - dy * 8}, {x + 4, y - dy * 8}, color);
            }
        }
        for (std::size_t i = 0; i < a_graph.states.size(); ++i)
        {
            const auto &node = a_graph.states[i];
            const auto at = position(i);
            ImGui::SetCursorScreenPos(at);
            ImGui::PushID(int(i));
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImGui::GetColorU32(i == a_selected ? ImGuiCol_ButtonActive : ImGuiCol_FrameBg));
            const auto title = (i == a_graph.entry ? "> " : "") + node.name +
                               (node.points.empty() ? "\nClip " + std::to_string(node.clip) : "\nBlend 2D") +
                               "###State";
            if (ImGui::Button(title.c_str(), {width, height}))
            {
                a_selected = i;
            }
            ImGui::PopStyleColor();
            if (i == a_playing)
            {
                draw->AddRect(at, {at.x + width, at.y + height}, k_highlight, 4);
            }
            if (!a_readOnly && a_graph.transitions.size() < k_maxAnimationTransitions)
            {
                if (ImGui::BeginDragDropSource())
                {
                    auto source = static_cast<std::uint16_t>(i);
                    ImGui::SetDragDropPayload("CUE_ANIM_STATE", &source, sizeof(source));
                    ImGui::Text("%s ->", node.name.c_str());
                    ImGui::EndDragDropSource();
                    draw->AddLine({at.x + width * 0.5f, at.y + height * 0.5f}, ImGui::GetMousePos(), k_arrow, 2);
                }
                if (ImGui::BeginDragDropTarget())
                {
                    if (const auto *payload = ImGui::AcceptDragDropPayload("CUE_ANIM_STATE"))
                    {
                        std::uint16_t from = 0;
                        if (payload->DataSize == sizeof(from))
                        {
                            std::memcpy(&from, payload->Data, sizeof(from));
                            if (from != i && from < a_graph.states.size())
                            {
                                a_graph.transitions.push_back({from, static_cast<std::uint16_t>(i)});
                                a_selected = from;
                            }
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

/// @brief 型の変更により条件値の意味が変わる場合は初期化する
void edit_conditions(const EditorUiContext &a_context, const AnimationController &a_graph, AnimationTransition &a_edge)
{
    constexpr std::array k_comparisons{"==", "!=", "<", "<=", ">", ">="};
    for (std::size_t i = 0; i < a_edge.conditions.size(); ++i)
    {
        auto &test = a_edge.conditions[i];
        const EditorIdScope id(("Condition" + std::to_string(i)).c_str());
        const auto &parameters = a_graph.parameters;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        if (ImGui::BeginCombo("##Parameter", parameters[test.parameter].name.c_str()))
        {
            for (std::size_t p = 0; p < parameters.size(); ++p)
            {
                ImGui::PushID(int(p));
                if (ImGui::Selectable(parameters[p].name.c_str(), p == test.parameter) && p != test.parameter)
                {
                    test.parameter = static_cast<std::uint16_t>(p);
                    test.value = parameters[p].kind == AnimationParameterKind::Trigger ? 1.0 : 0.0;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        int op = int(test.comparison);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4);
        if (ImGui::Combo("##Compare", &op, k_comparisons.data(), int(k_comparisons.size())))
        {
            test.comparison = static_cast<AnimationComparison>(op);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
        edit_value("##Value", parameters[test.parameter].kind, test.value);
        ImGui::SameLine();
        if (ImGui::SmallButton(a_context.text("Remove condition", "条件を削除")))
        {
            a_edge.conditions.erase(a_edge.conditions.begin() + i);
            break;
        }
    }
    if (!a_graph.parameters.empty() && a_edge.conditions.size() < k_maxAnimationConditions &&
        ImGui::Button(a_context.text("+ Condition###AddCondition", "＋ 条件###AddCondition")))
    {
        auto &test = a_edge.conditions.emplace_back();
        test.value = a_graph.parameters[0].kind == AnimationParameterKind::Trigger ? 1.0 : 0.0;
    }
}

/// @brief 選択中の状態から出る複数の遷移と条件を、同点時の評価順に表示する
void edit_transitions(const EditorUiContext &a_context, AnimationController &a_graph, std::size_t a_selected)
{
    ImGui::SeparatorText(a_context.text("Outgoing transitions", "この状態からの遷移"));
    const auto &states = a_graph.states;
    if (states.size() > 1 && a_graph.transitions.size() < k_maxAnimationTransitions &&
        ImGui::BeginCombo("##AddTransition", a_context.text("+ Transition to...", "＋ 遷移先を選択")))
    {
        for (std::size_t to = 0; to < states.size(); ++to)
        {
            if (to != a_selected && ImGui::Selectable(states[to].name.c_str()))
            {
                a_graph.transitions.push_back({static_cast<std::uint16_t>(a_selected), static_cast<std::uint16_t>(to)});
            }
        }
        ImGui::EndCombo();
    }
    for (std::size_t i = 0; i < a_graph.transitions.size(); ++i)
    {
        auto &edge = a_graph.transitions[i];
        if (edge.from != a_selected)
        {
            continue;
        }
        const EditorIdScope id(("Edge" + std::to_string(i)).c_str());
        if (!ImGui::TreeNodeEx("##Transition", ImGuiTreeNodeFlags_DefaultOpen, "%s -> %s  (P%d)",
                               states[edge.from].name.c_str(), states[edge.to].name.c_str(), edge.priority))
        {
            continue;
        }
        ImGui::DragFloat(a_context.text("Duration (s)", "遷移時間（秒）"), &edge.seconds, 0.01f, 0, 60, "%.3f",
                         ImGuiSliderFlags_AlwaysClamp);
        ImGui::InputInt(a_context.text("Priority", "優先順位"), &edge.priority);
        ImGui::Checkbox(a_context.text("Interruptible", "割り込み可"), &edge.canInterrupt);
        ImGui::SameLine();
        bool hasExit = edge.exitTime >= 0;
        if (ImGui::Checkbox("Exit Time", &hasExit))
        {
            edge.exitTime = hasExit ? 1.0f : -1.0f;
        }
        if (hasExit)
        {
            ImGui::SliderFloat(a_context.text("Normalized time", "正規化時間"), &edge.exitTime, 0, 1, "%.3f",
                               ImGuiSliderFlags_AlwaysClamp);
        }
        edit_conditions(a_context, a_graph, edge);
        const bool remove = ImGui::Button(a_context.text("Remove transition", "遷移を削除"));
        ImGui::TreePop();
        if (remove)
        {
            a_graph.transitions.erase(a_graph.transitions.begin() + i);
            break;
        }
    }
}

/// @brief 二軸には異なる Float のみ割り当てる
void edit_axis(const char *a_label, const AnimationController &a_graph, std::uint16_t &a_axis, std::uint16_t a_other)
{
    const auto &parameters = a_graph.parameters;
    if (ImGui::BeginCombo(a_label, parameters[a_axis].name.c_str()))
    {
        for (std::size_t i = 0; i < parameters.size(); ++i)
        {
            if (parameters[i].kind == AnimationParameterKind::Float && i != a_other &&
                ImGui::Selectable(parameters[i].name.c_str(), i == a_axis))
            {
                a_axis = static_cast<std::uint16_t>(i);
            }
        }
        ImGui::EndCombo();
    }
}

/// @brief 点は操作中に表示範囲を飛び出さないようにし、数値欄から範囲外の座標も入力できるようにする
void draw_blend_plane(AnimationControllerState &a_state, const AnimationPlaybackFrame *a_frame)
{
    float extent = 1;
    for (const auto &point : a_state.points)
    {
        extent = (std::max)({extent, std::abs(point.x), std::abs(point.y)});
    }
    const auto start = ImGui::GetCursorScreenPos();
    const auto side = std::clamp(ImGui::GetContentRegionAvail().x, 90.0f, ImGui::GetFontSize() * 15);
    const ImVec2 center{start.x + side / 2, start.y + side / 2};
    auto *draw = ImGui::GetWindowDrawList();
    const auto lines = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    draw->AddRectFilled(start, {start.x + side, start.y + side}, ImGui::GetColorU32(ImGuiCol_FrameBg), 4);
    draw->AddLine({start.x, center.y}, {start.x + side, center.y}, lines);
    draw->AddLine({center.x, start.y}, {center.x, start.y + side}, lines);
    const float radius = side * 0.5f - 18;
    for (std::size_t i = 0; i < a_state.points.size(); ++i)
    {
        auto &point = a_state.points[i];
        const ImVec2 at{center.x + point.x / extent * radius, center.y - point.y / extent * radius};
        const EditorIdScope id(("Point" + std::to_string(i)).c_str());
        ImGui::SetCursorScreenPos({at.x - 8, at.y - 8});
        ImGui::InvisibleButton("##MovePoint", {16, 16});
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        {
            const auto mouse = ImGui::GetMousePos();
            point.x = std::clamp((mouse.x - center.x) / radius, -1.0f, 1.0f) * extent;
            point.y = std::clamp((center.y - mouse.y) / radius, -1.0f, 1.0f) * extent;
        }
        float weight = 0;
        if (a_frame && a_frame->motion.blend)
        {
            for (const auto &sample : *a_frame->motion.blend)
            {
                if (point.clip == sample.clip)
                {
                    weight += sample.weight;
                }
            }
        }
        draw->AddCircleFilled(at, 5 + 5 * weight,
                              weight > 0 ? IM_COL32(87, 215, 181, 255) : IM_COL32(248, 180, 89, 255));
        draw->AddText({at.x + 6, at.y - 14}, ImGui::GetColorU32(ImGuiCol_Text), std::to_string(i + 1).c_str());
    }
    ImGui::SetCursorScreenPos(start);
    ImGui::Dummy({side, side});
}

/// @brief 二軸の初期化に不足している Float は新規追加し、既存パラメーターや Clip を消さない
void edit_blend(const EditorUiContext &a_context, AnimationController &a_graph, AnimationControllerState &a_state,
                const AnimationPlaybackFrame *a_frame)
{
    auto &points = a_state.points;
    auto &params = a_graph.parameters;
    bool enabled = !points.empty();
    const auto count = std::ranges::count(params, AnimationParameterKind::Float, &AnimationParameter::kind);
    {
        const EditorDisabledScope full(!enabled && count + k_maxAnimationParameters - params.size() < 2);
        if (ImGui::Checkbox("2D Blend Tree", &enabled))
        {
            if (enabled)
            {
                for (auto i = count; i < 2; ++i)
                {
                    params.push_back({free_name(params, "Axis")});
                }
                auto x = std::ranges::find(params, AnimationParameterKind::Float, &AnimationParameter::kind);
                auto y =
                    std::ranges::find(x + 1, params.end(), AnimationParameterKind::Float, &AnimationParameter::kind);
                a_state.xParameter = static_cast<std::uint16_t>(x - params.begin());
                a_state.yParameter = static_cast<std::uint16_t>(y - params.begin());
                const auto second =
                    static_cast<std::uint16_t>(a_context.selectedModelClips.size() > 1 && a_state.clip == 0 ? 1 : 0);
                points = {{a_state.clip, -1, 0}, {second, 1, 0}};
            }
            else
            {
                points.clear();
            }
        }
    }
    if (!enabled)
    {
        return;
    }
    edit_axis("X", a_graph, a_state.xParameter, a_state.yParameter);
    edit_axis("Y", a_graph, a_state.yParameter, a_state.xParameter);
    draw_blend_plane(a_state, a_frame);
    for (std::size_t i = 0; i < points.size(); ++i)
    {
        auto &point = points[i];
        const EditorIdScope id(("Blend" + std::to_string(i)).c_str());
        ImGui::Text("%u", unsigned(i + 1));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
        edit_clip(a_context, "##BlendClip", point.clip);
        ImGui::SameLine();
        float xy[] = {point.x, point.y};
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
        if (ImGui::DragFloat2("##Position", xy, 0.01f))
        {
            point.x = xy[0];
            point.y = xy[1];
        }
        ImGui::SameLine();
        if (points.size() > 2 && ImGui::SmallButton(a_context.text("Remove point", "点を削除")))
        {
            points.erase(points.begin() + i);
            break;
        }
    }
    if (points.size() < k_maxAnimationBlendPoints && ImGui::Button(a_context.text("+ Point", "＋ ブレンド点")))
    {
        float y = 0;
        while (std::ranges::any_of(points, [y](const auto &a_point) { return a_point.x == 0 && a_point.y == y; }))
        {
            y += 1.0f;
        }
        points.push_back({a_state.clip, 0, y});
    }
}

/// @brief 試験入力は切り離した Component だけに送り、Trigger の消費を含めた実行値を再取得する
bool preview_parameters(const EditorUiContext &a_context, const AnimationController &a_graph,
                        MeshRendererComponent &a_player)
{
    if (a_graph.parameters.empty() || !ImGui::CollapsingHeader(a_context.text("Preview inputs", "試験入力")))
    {
        return true;
    }
    for (std::size_t i = 0; i < a_graph.parameters.size(); ++i)
    {
        const auto &item = a_graph.parameters[i];
        const EditorIdScope id(("Live" + std::to_string(i)).c_str());
        auto value = a_player.animation_parameter(i).value_or(item.initial);
        bool changed = false;
        if (item.kind == AnimationParameterKind::Trigger)
        {
            changed = ImGui::Button(item.name.c_str());
            value = 1;
        }
        else
        {
            changed = edit_value(item.name.c_str(), item.kind, value);
        }
        if (changed && !a_player.set_animation_parameter(item.name, item.kind, value).has_value())
        {
            return false;
        }
    }
    return true;
}
} // namespace

void draw_controller_reference(const SceneDescriptor &a_scene, const SceneObjectDescriptor &a_object,
                               const EditorUiContext &a_context, EditorUiState &a_state,
                               std::vector<EditorAction> &a_actions)
{
    draw_controller_choices(a_scene, a_object, a_context, a_actions);
    const auto &mesh = *a_object.mesh;
    if (mesh.controller)
    {
        if (ImGui::Button(a_context.text("Animation Editor...", "アニメーションエディター...")))
        {
            a_state.isAnimationEditorVisible = true;
            ImGui::SetWindowFocus("Animation Editor###AnimationEditor");
        }
        ImGui::SameLine();
        if (ImGui::Button(a_context.text("Make unique###CopyController", "独立コピー###CopyController")))
        {
            auto copy = *mesh.controller;
            copy.id.clear();
            emit_editor_action(a_actions, EditorActionKind::SetAnimationController, a_object.objectId);
            a_actions.back().animationController = std::make_shared<const AnimationController>(std::move(copy));
        }
    }
    else if (!a_context.selectedModelClips.empty() &&
             ImGui::Button(a_context.text("+ Controller###NewController", "＋ コントローラー###NewController")))
    {
        AnimationController graph;
        graph.name = "Controller";
        auto &entry = graph.states.emplace_back();
        entry.name = "State1";
        const auto clip =
            mesh.locomotion ? mesh.locomotion->clips.front() : mesh.animation.value_or(AnimationPlayback{}).clip;
        entry.clip = clip < a_context.selectedModelClips.size() ? clip : 0;
        emit_editor_action(a_actions, EditorActionKind::SetAnimationController, a_object.objectId);
        a_actions.back().animationController = std::make_shared<const AnimationController>(std::move(graph));
        a_state.isAnimationEditorVisible = true;
    }
}

void AnimationStateEditor::draw_controller(const SceneDocument &a_document, const SceneObjectDescriptor &a_object,
                                           const EditorUiContext &a_context, const AnimationPlaybackFrame *a_live,
                                           std::vector<EditorAction> &a_actions)
{
    const auto &mesh = *a_object.mesh;
    const bool playing = a_context.isPlaying || a_context.isPlayBusy;
    const bool changedSource = !m_source || (m_source != mesh.controller && *m_source != *mesh.controller);
    if (changedSource || m_objectId != a_object.objectId || m_player.mesh_id() != mesh.assetId)
    {
        if (changedSource)
        {
            m_source = mesh.controller;
            m_draft = *m_source;
            m_selected = m_draft.entry;
        }
        m_objectId = a_object.objectId;
        m_previewController.reset();
        m_graph.reset();
    }
    if (playing)
    {
        // 同じ Clip を使う複数の状態があるため、Play の状態番号が届かない場合だけ Clip から推定する
        auto view = *mesh.controller;
        auto current = view.states.size();
        if (a_live)
        {
            if (a_live->controllerState && *a_live->controllerState < view.states.size())
            {
                current = *a_live->controllerState;
            }
            else if (std::ranges::count(view.states, a_live->playback.clip, &AnimationControllerState::clip) == 1)
            {
                current = std::ranges::find(view.states, a_live->playback.clip, &AnimationControllerState::clip) -
                          view.states.begin();
            }
            ImGui::Text("%s   /   Clip %u   %.2f s",
                        current < view.states.size() ? view.states[current].name.c_str() : "—",
                        unsigned(a_live->playback.clip), a_live->elapsedSeconds);
        }
        draw_state_graph(a_context, view, m_selected, current, true);
        return;
    }
    const auto &scene = a_document.scene().descriptor();
    const auto clips = a_context.selectedModelClips;
    const auto references = reference_count(scene, *m_source);
    ImGui::Text("%s   /   %s", a_object.name.c_str(), m_source->id.c_str());
    ImGui::TextDisabled(a_context.text("Shared by %u object(s) in this scene. Apply before switching assets.",
                                       "このシーンで %u 個が参照中。別のアセットへ移る前に適用してください。"),
                        unsigned(references));
    const EditorDisabledScope blocked(!a_context.canManageAssets || a_document.is_transform_editing());
    const bool valid = is_valid_animation_controller(m_draft);
    const bool resolved = clips_available(m_draft, clips.size());
    const bool dirty = m_draft != *m_source;
    {
        const EditorDisabledScope unavailable(!valid || !resolved || !dirty);
        if (ImGui::Button(a_context.text("Apply controller###ApplyController", "共有設定を適用###ApplyController")))
        {
            emit_editor_action(a_actions, EditorActionKind::SetAnimationController, a_object.objectId);
            a_actions.back().animationController = std::make_shared<const AnimationController>(m_draft);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Revert###RevertController", "変更を戻す###RevertController")))
    {
        m_draft = *m_source;
        m_selected = m_draft.entry;
        m_previewController.reset();
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button(m_paused ? a_context.text("Resume", "再開") : a_context.text("Pause", "一時停止")))
    {
        m_paused = !m_paused;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Restart", "先頭から")))
    {
        m_previewController.reset();
    }

    const auto prepare = [&]
    {
        if (!m_previewController || *m_previewController != m_draft || m_playback != mesh.animation)
        {
            auto snapshot = std::make_shared<const AnimationController>(m_draft);
            if (!m_player.set_mesh_id(mesh.assetId, mesh.modelMeshIndex).has_value() ||
                !m_player
                     .configure_controller(snapshot, mesh.animation ? mesh.animation->layers : nullptr,
                                           mesh.animation ? mesh.animation->rig : nullptr)
                     .has_value())
            {
                return false;
            }
            m_previewController = std::move(snapshot);
            m_playback = mesh.animation;
        }
        if (!preview_parameters(a_context, m_draft, m_player))
        {
            return false;
        }
        const auto clip = m_player.animation()->playback.clip;
        return m_paused ||
               m_player.advance_animation(ImGui::GetIO().DeltaTime, clips[clip].durationSeconds).has_value();
    };
    if (!valid || !resolved)
    {
        ImGui::TextColored({1, 0.49f, 0.32f, 1}, "%s",
                           !resolved
                               ? a_context.text("Assign the missing clips.", "未解決のクリップを割り当ててください。")
                               : a_context.text("Check unique names, parameters and blend coordinates.",
                                                "名前の重複や空欄、条件とブレンド点の座標を確認してください。"));
    }
    else if (!(m_hasPreview = prepare()))
    {
        ImGui::TextUnformatted(a_context.text("Preview unavailable", "試験再生を開始できません。"));
    }
    const auto frame = m_player.animation();
    const auto current =
        frame && m_hasPreview ? frame->controllerState.value_or(m_player.controller_state()) : m_draft.states.size();
    if (frame && m_hasPreview)
    {
        ImGui::Text("%s   /   Clip %u   %.2f s", m_draft.states[current].name.c_str(), unsigned(frame->playback.clip),
                    frame->elapsedSeconds);
        if (frame->playback.fromClip && frame->elapsedSeconds < frame->playback.transitionSeconds)
        {
            ImGui::ProgressBar(static_cast<float>(frame->elapsedSeconds / frame->playback.transitionSeconds));
        }
        if (frame->motion.blend)
        {
            for (const auto &sample : *frame->motion.blend)
            {
                ImGui::Text("Clip %u    %.1f%%", unsigned(sample.clip), sample.weight * 100);
            }
        }
    }
    edit_name(a_context.text("Controller name", "コントローラー名"), m_draft.name);
    draw_parameters(a_context, m_draft);
    auto &states = m_draft.states;
    m_selected = (std::min)(m_selected, states.size() - 1);
    if (states.size() < k_maxAnimationStates &&
        ImGui::Button(a_context.text("+ State###AddState", "＋ 状態###AddState")))
    {
        states.push_back({free_name(states, "State")});
        m_selected = states.size() - 1;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Set entry###SetEntry", "開始状態にする###SetEntry")))
    {
        m_draft.entry = static_cast<std::uint16_t>(m_selected);
    }
    if (states.size() > 1)
    {
        ImGui::SameLine();
        if (ImGui::Button(a_context.text("Remove state###RemoveState", "状態を削除###RemoveState")))
        {
            remove_state(m_draft, m_selected);
            m_selected = m_draft.entry;
        }
    }
    ImGui::TextDisabled(
        "%s", a_context.text("Drag from a state to its destination.", "状態を遷移先へドラッグして接続します。"));
    draw_state_graph(a_context, m_draft, m_selected, current, false);
    auto &state = states[m_selected];
    edit_name(a_context.text("State name", "状態名"), state.name);
    edit_clip(a_context, a_context.text("Base clip", "基準クリップ"), state.clip);
    ImGui::SliderFloat(a_context.text("Speed", "再生速度"), &state.speed, 0, 16, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::Checkbox(a_context.text("Loop", "ループ"), &state.isLooping);
    edit_transitions(a_context, m_draft, m_selected);
    edit_blend(a_context, m_draft, state, frame && current == m_selected ? &*frame : nullptr);
}
} // namespace cue

#include "EditorUiPanels.h"
#include "GameUiLabels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

#include <RenderData/GameUiPlacement.h>

namespace cue
{
namespace
{
struct PreviewElement final
{
    const SceneObjectDescriptor *object;
    GameUiElement element;
    std::optional<std::size_t> parent;
    std::optional<gameUiBounds> rect;
};

constexpr gameUiBounds k_screen{0, 0, 1, 1};

/// @brief Scene の既存の親索引を使い、実行時と同じ最寄りの UI 親と描画枠を解決する
[[nodiscard]] std::vector<PreviewElement> build_preview(const Scene &a_scene,
                                                        const EditorUiState::GameUiEditorState &a_drag)
{
    std::vector<PreviewElement> nodes;
    const auto &objects = a_scene.descriptor().objects;
    const auto parents = a_scene.parents();
    for (const auto &object : objects)
    {
        if (object.gameUi && object.isActive && nodes.size() < k_maxGameUiWidgets)
        {
            const auto &element = a_drag.objectId == object.objectId ? a_drag.next : *object.gameUi;
            nodes.push_back({&object, element, {}, {}});
        }
    }
    for (auto &node : nodes)
    {
        if (parents.empty())
        {
            break;
        }
        auto parent = parents[static_cast<std::size_t>(node.object - objects.data())];
        while (parent)
        {
            const auto found = std::ranges::find(nodes, &objects[*parent], &PreviewElement::object);
            if (found != nodes.end())
            {
                node.parent = static_cast<std::size_t>(found - nodes.begin());
                break;
            }
            parent = parents[*parent];
        }
    }
    for (std::size_t index = 0; index < nodes.size(); ++index)
    {
        (void)arrange_game_ui(nodes, index);
    }
    return nodes;
}

/// @brief Canvas が選択されていれば子、通常の UI なら同じ親の下に作る
void add_element(const SceneObjectDescriptor *a_selected, std::size_t a_kind, const char *a_label,
                 EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    GameUiElement ui;
    ui.kind = static_cast<GameUiElementKind>(a_kind);
    ui.anchor = {0.5f, 0.5f};
    ui.size = {0.24f, 0.08f};
    if (ui.kind == GameUiElementKind::Canvas)
    {
        ui.size = {1.0f, 1.0f};
    }
    else if (ui.kind == GameUiElementKind::Image)
    {
        ui.size = {0.2f, 0.2f};
    }
    else if (ui.kind == GameUiElementKind::Bar || ui.kind == GameUiElementKind::Slider)
    {
        ui.initialValue = 0.5f;
    }
    else
    {
        ui.text = a_label;
    }
    // 連続して追加しても同じ位置に重ならないよう、選択した兄弟の下にそろえる
    if (a_selected && a_selected->gameUi && a_selected->gameUi->kind != GameUiElementKind::Canvas &&
        ui.kind != GameUiElementKind::Canvas)
    {
        const auto &previous = *a_selected->gameUi;
        for (std::size_t axis = 0; axis < 2; ++axis)
        {
            auto position = previous.offset[axis] + previous.anchor[axis] * (1.0f - previous.size[axis]);
            if (axis == 1)
            {
                position += previous.size[axis] + 0.015f;
                if (position + ui.size[axis] > 1.0f)
                {
                    position = 0.0f;
                }
            }
            const auto space = 1.0f - ui.size[axis];
            ui.offset[axis] = std::clamp(position, 0.0f, space) - ui.anchor[axis] * space;
        }
    }
    finish_transform_input(a_state, a_actions);
    emit_editor_action(a_actions, EditorActionKind::AddGameUi);
    auto &action = a_actions.back();
    action.objectName = a_label;
    action.componentValues = std::move(ui);
    if (a_selected && a_selected->gameUi)
    {
        action.parentObjectId = a_selected->gameUi->kind == GameUiElementKind::Canvas
                                    ? a_selected->objectId : a_selected->parentObjectId.value_or("");
    }
}

/// @brief 親の Pixel 寸法から相対量へ戻し、右下の拡縮中は左上を固定する
void update_drag(EditorUiState::GameUiEditorState &a_drag, ImVec2 a_mouse)
{
    const std::array delta{(a_mouse.x - a_drag.origin.x) / a_drag.parentSize.x,
                           (a_mouse.y - a_drag.origin.y) / a_drag.parentSize.y};
    auto next = a_drag.before;
    for (std::size_t axis = 0; axis < 2; ++axis)
    {
        const auto anchor = next.anchor[axis];
        const float origin = next.offset[axis] + anchor * (1.0f - next.size[axis]);
        if (a_drag.isResize)
        {
            const float limit = (std::max)(0.0001f, 1.0f - origin);
            next.size[axis] = std::clamp(next.size[axis] + delta[axis], (std::min)(0.001f, limit), limit);
        }
        const auto space = 1.0f - next.size[axis];
        const auto position = std::clamp(origin + (a_drag.isResize ? 0.0f : delta[axis]), 0.0f, space);
        next.offset[axis] = position - anchor * space;
    }
    if (valid_game_ui_element(next))
    {
        a_drag.next = std::move(next);
    }
}

/// @brief テクスチャは名前で扱い、実際の画素は Game View に任せて矩形と文字の収まりを編集する
void draw_preview(const PreviewElement &a_node, ImVec2 a_min, ImVec2 a_max, bool a_selected,
                  bool a_canDrag, float a_fontScale)
{
    auto *draw = ImGui::GetWindowDrawList();
    const auto &element = a_node.element;
    const auto accent = IM_COL32(72, 182, 238, 255);
    const auto edge = a_selected ? accent : IM_COL32(135, 152, 168, 192);
    if (element.kind != GameUiElementKind::Canvas)
    {
        const auto background = element.kind == GameUiElementKind::Button ? IM_COL32(39, 91, 121, 255)
                                                                         : IM_COL32(34, 45, 58, 245);
        draw->AddRectFilled(a_min, a_max, background, 2.0f);
        if (element.kind == GameUiElementKind::Bar || element.kind == GameUiElementKind::Slider)
        {
            draw->AddRectFilled(a_min, {a_min.x + (a_max.x - a_min.x) * element.initialValue, a_max.y}, accent);
        }
        if (element.kind == GameUiElementKind::Checkbox && element.initialValue >= 0.5f)
        {
            draw->AddRectFilled(a_min, {(std::min)(a_max.x, a_min.x + 5), a_max.y}, accent);
        }
        const auto &text = element.text.empty() ? a_node.object->name : element.text;
        const auto size = (std::max)(8.0f, a_fontScale * 23.0f);
        const auto measured = ImGui::GetFont()->CalcTextSizeA(size, 1e6f, 0, text.c_str());
        const ImVec2 pos{a_min.x + (std::max)(2.0f, (a_max.x - a_min.x - measured.x) / 2.0f),
                         a_min.y + (a_max.y - a_min.y - measured.y) / 2.0f};
        draw->PushClipRect(a_min, a_max, true);
        draw->AddText(ImGui::GetFont(), size, pos, IM_COL32_WHITE, text.c_str());
        draw->PopClipRect();
    }
    draw->AddRect(a_min, a_max, edge, 0.0f, a_selected ? 2.0f : 1.0f);
    if (a_selected && a_canDrag)
    {
        draw->AddRectFilled({a_max.x - 8, a_max.y - 8}, a_max, accent);
    }
}
} // namespace

/// @brief 選択は Hierarchy・Inspector と共有し、サイズと位置だけを編集中のコピーに適用する
void draw_game_ui_editor(const SceneDocument &a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                         std::vector<EditorAction> &a_actions)
{
    auto &ui = a_state.gameUiEditor;
    if (!ui.isVisible)
    {
        ui.objectId.clear();
        return;
    }
    ImGui::SetNextWindowSize({800.0f, 540.0f}, ImGuiCond_FirstUseEver);
    PanelScope panel(a_context.text("UI Editor###GameUiEditor", "UI エディター###GameUiEditor"), 0, &ui.isVisible);
    if (!panel.is_visible() || !ui.isVisible)
    {
        ui.objectId.clear();
        return;
    }
    const bool editable = a_context.isProjectOpen && !a_context.isPlaying && !a_context.isPlayBusy &&
                          !a_context.isBuildConfirmationRequested && !a_context.isUnsavedConfirmationRequested;
    const auto &scene = a_document.scene().descriptor();
    const auto selected = a_document.selected_object_id();
    const auto current = std::ranges::find(scene.objects, selected, &SceneObjectDescriptor::objectId);
    if (!editable || ui.revision != a_document.revision() || selected != ui.objectId ||
        ImGui::IsKeyPressed(ImGuiKey_Escape))
    {
        ui.objectId.clear();
    }
    const std::array presets{"1920 x 1080", "1280 x 720", "1024 x 768", "2560 x 1080", "1080 x 1920"};
    constexpr std::array widths{1920, 1280, 1024, 2560, 1080};
    constexpr std::array heights{1080, 720, 768, 1080, 1920};
    ImGui::SetNextItemWidth(145);
    ImGui::Combo("##GameUiResolution", &ui.resolution, presets.data(), static_cast<int>(presets.size()));
    const auto preset = static_cast<std::size_t>(ui.resolution);
    ImGui::SameLine();
    const auto count = std::ranges::count_if(scene.objects, [](const auto &a_object)
    { return a_object.gameUi.has_value(); });
    {
        EditorDisabledScope disabled(!editable || static_cast<std::size_t>(count) >= k_maxGameUiWidgets);
        if (ImGui::BeginCombo("##NewUi", a_context.text("+ Add", "+ 追加"), ImGuiComboFlags_WidthFitPreview))
        {
            const auto labels = game_ui_kind_labels(a_context);
            for (std::size_t i = 0; i < labels.size(); ++i)
            {
                if (ImGui::Selectable(labels[i]))
                {
                    add_element(current == scene.objects.end() ? nullptr : &*current, i, labels[i], a_state, a_actions);
                }
            }
            ImGui::EndCombo();
        }
    }
    ImGui::SameLine();
    ImGui::Text("%zu / %zu", static_cast<std::size_t>(count), k_maxGameUiWidgets);
    if (current != scene.objects.end() && current->gameUi)
    {
        ImGui::SameLine();
        ImGui::TextUnformatted(current->name.c_str());
    }

    if (!ui.objectId.empty())
    {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        {
            update_drag(ui, ImGui::GetMousePos());
        }
        else
        {
            ui.objectId.clear();
        }
        if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        {
            if (ui.before != ui.next)
            {
                emit_editor_action(a_actions, EditorActionKind::SetComponentValues, ui.objectId);
                a_actions.back().componentValues = ui.next;
            }
            ui.objectId.clear();
        }
    }
    const auto available = ImGui::GetContentRegionAvail();
    const float scale = (std::min)(available.x / widths[preset], available.y / heights[preset]);
    if (scale <= 0.0f)
    {
        return;
    }
    const ImVec2 size{widths[preset] * scale, heights[preset] * scale};
    const auto area = ImGui::GetCursorScreenPos();
    const ImVec2 origin{area.x + (available.x - size.x) / 2, area.y + (available.y - size.y) / 2};
    ImGui::SetCursorScreenPos(origin);
    ImGui::InvisibleButton("##LayoutCanvas", size);
    const bool clicked = editable && ImGui::IsItemClicked(ImGuiMouseButton_Left);
    const auto mouse = ImGui::GetMousePos();
    auto *draw = ImGui::GetWindowDrawList();
    const ImVec2 end{origin.x + size.x, origin.y + size.y};
    draw->AddRectFilled(origin, end, IM_COL32(17, 23, 31, 255));
    draw->PushClipRect(origin, end, true);
    const auto nodes = build_preview(a_document.scene(), ui);
    const PreviewElement *hit = nullptr;
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it)
    {
        const auto &rect = *it->rect;
        if (!valid_game_ui_rect(rect))
        {
            continue;
        }
        const ImVec2 a{origin.x + rect[0] * size.x, origin.y + rect[1] * size.y};
        const ImVec2 b{a.x + rect[2] * size.x, a.y + rect[3] * size.y};
        const bool manual = !it->parent || nodes[*it->parent].element.childLayout == GameUiChildLayout::Free;
        draw_preview(*it, a, b, it->object->objectId == selected, editable && manual, scale);
        if (clicked && mouse.x >= a.x && mouse.y >= a.y && mouse.x < b.x && mouse.y < b.y &&
            (!hit || (it->element.kind != GameUiElementKind::Canvas &&
                      (hit->element.kind == GameUiElementKind::Canvas || hit->object->objectId != selected))))
        {
            hit = &*it;
        }
    }
    draw->PopClipRect();
    if (!hit)
    {
        return;
    }
    const auto &id = hit->object->objectId;
    if (selected != id)
    {
        finish_transform_input(a_state, a_actions);
        emit_editor_action(a_actions, EditorActionKind::SelectObject, id);
    }
    if (hit->parent && nodes[*hit->parent].element.childLayout != GameUiChildLayout::Free)
    {
        return;
    }
    const auto &parent = hit->parent ? *nodes[*hit->parent].rect : k_screen;
    const auto &rect = *hit->rect;
    ui.objectId = id;
    ui.revision = a_document.revision();
    ui.before = ui.next = hit->element;
    ui.origin = mouse;
    ui.parentSize = {size.x * parent[2], size.y * parent[3]};
    ui.isResize = selected == id && mouse.x >= origin.x + size.x * (rect[0] + rect[2]) - 10 &&
                  mouse.y >= origin.y + size.y * (rect[1] + rect[3]) - 10;
}
} // namespace cue

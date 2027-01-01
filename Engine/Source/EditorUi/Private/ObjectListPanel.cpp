#include "EditorUiPanels.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace cue
{
namespace
{
/// @brief 空白の背景だけを Row と同じ色・高さで描き、Scroll 範囲と入力領域を増やさない
void draw_empty_rows(ImVec2 a_origin, float a_width, std::size_t a_rowIndex)
{
    const float rowHeight = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2;
    auto *drawList = ImGui::GetWindowDrawList();
    const auto clipMin = drawList->GetClipRectMin();
    const auto clipMax = drawList->GetClipRectMax();
    const float right = (std::min)(a_origin.x + a_width, clipMax.x);
    const float left = (std::max)(a_origin.x, clipMin.x);
    if (right <= left || rowHeight <= 0)
    {
        return;
    }

    // 削除や Scroll の直後に空白の先頭が表示外でも、見える行から描画する
    const float skippedRows = std::floor((std::max)(clipMin.y - a_origin.y, 0.0f) / rowHeight);
    auto rowIndex = a_rowIndex + static_cast<std::size_t>(skippedRows);
    const ImU32 colors[]{ImGui::GetColorU32(ImGuiCol_TableRowBg), ImGui::GetColorU32(ImGuiCol_TableRowBgAlt)};
    for (float top = a_origin.y + skippedRows * rowHeight; top < clipMax.y; top += rowHeight, ++rowIndex)
    {
        drawList->AddRectFilled({left, (std::max)(top, clipMin.y)}, {right, (std::min)(top + rowHeight, clipMax.y)},
                                colors[rowIndex % 2]);
    }
}

/// @brief Project Folders と同じ Style で、親の幹を次の子まで伸ばして枝を描く
void draw_tree_branch(ImVec2 &a_parent, ImVec2 a_child)
{
    const auto &style = ImGui::GetStyle();
    if (style.TreeLinesSize <= 0)
    {
        return;
    }

    auto *drawList = ImGui::GetWindowDrawList();
    const auto color = ImGui::GetColorU32(ImGuiCol_TreeLines);
    a_child.x = std::trunc(a_child.x);
    a_child.y = std::trunc(a_child.y);
    const float width = (std::max)(a_child.x - a_parent.x, 0.0f);
    const float rounding = std::clamp(style.TreeLinesRounding, 0.0f, width);
    const float endY = a_child.y - rounding;
    const float clipTop = drawList->GetClipRectMin().y;
    const float clipBottom = drawList->GetClipRectMax().y;
    const float start = (std::max)(a_parent.y, clipTop);
    const float end = (std::min)(endY, clipBottom);
    if (start < end)
    {
        drawList->AddLine({a_parent.x, start}, {a_parent.x, end}, color, style.TreeLinesSize);
    }
    a_parent.y = endY;

    if (width > 0 && a_child.y >= clipTop && endY < clipBottom)
    {
        if (rounding > 0)
        {
            drawList->PathArcToFast({a_parent.x + rounding + 0.5f, endY}, rounding, 6, 3);
            drawList->PathLineTo({a_child.x + 0.5f, a_child.y});
            drawList->PathStroke(color, style.TreeLinesSize);
        }
        else
        {
            drawList->AddLine({a_parent.x, a_child.y}, a_child, color, style.TreeLinesSize);
        }
    }
}

constexpr char k_deleteHierarchyPopup[] = "###DeleteHierarchy";
constexpr auto k_objectIconColor = IM_COL32(255, 159, 67, 255);

/// @brief TreeNode の操作領域を保ったまま、Object と Component の Glyph を別々に描く
const char *draw_object_label(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context, ImVec2 a_position)
{
    auto *drawList = ImGui::GetWindowDrawList();
    const float lineHeight = ImGui::GetTextLineHeight();
    const auto itemMin = ImGui::GetItemRectMin();
    const auto itemMax = ImGui::GetItemRectMax();
    a_position.x += ImGui::GetTreeNodeToLabelSpacing();
    a_position.y = (itemMin.y + itemMax.y - lineHeight) * 0.5f;
    const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    const bool isHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal);
    const auto draw = [&](std::string_view a_text, ImU32 a_color)
    {
        const auto *end = a_text.data() + a_text.size();
        drawList->AddText(a_position, a_color, a_text.data(), end);
        a_position.x += ImGui::CalcTextSize(a_text.data(), end).x;
    };

    draw(a_object.camera ? editor_icon::k_camera : editor_icon::k_object, ImGui::GetColorU32(k_objectIconColor));
    a_position.x += spacing;
    draw(a_object.name, ImGui::GetColorU32(ImGuiCol_Text));
    const char *tooltip = nullptr;
    const auto componentColor = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const auto component = [&](bool a_present, std::string_view a_glyph, const char *a_name)
    {
        if (a_present)
        {
            a_position.x += spacing;
            const auto start = a_position;
            draw(a_glyph, componentColor);
            if (isHovered && ImGui::IsMouseHoveringRect(start, {a_position.x, start.y + lineHeight}))
            {
                tooltip = a_name;
            }
        }
    };
    component(a_object.transform.has_value(), "\uE89F", a_context.text("Transform", "トランスフォーム"));
    component(a_object.camera.has_value(), editor_icon::k_camera, a_context.text("Camera", "カメラ"));
    component(a_object.pointLight.has_value(), editor_icon::k_light, a_context.text("Point Light", "点光源"));
    component(a_object.directionalLight.has_value(), editor_icon::k_light,
              a_context.text("Directional Light", "平行光源"));
    component(a_object.spotLight.has_value(), editor_icon::k_light, a_context.text("Spot Light", "スポットライト"));
    component(a_object.audioSource.has_value(), editor_icon::k_audio, a_context.text("Audio Source", "音源"));
    component(a_object.effect.has_value(), editor_icon::k_effect, a_context.text("Effect", "エフェクト"));
    component(a_object.mesh.has_value(), "\uE9FE", a_context.text("Mesh Renderer", "メッシュレンダラー"));
    component(a_object.material.has_value() || !a_object.materialSlotOverrides.empty(), "\uE421",
              a_object.material && a_object.material->isDecal ? a_context.text("Decal", "デカール")
                                                              : a_context.text("Material", "マテリアル"));
    component(!a_object.scripts.empty(), editor_icon::k_script, a_context.text("Scripts", "スクリプト"));
    return tooltip;
}

/// @brief 親変更を現在の Transform 編集の後へ並べる
void request_reparent(EditorUiState &a_state, std::vector<EditorAction> &a_actions, std::string_view a_child,
                      std::string_view a_parent)
{
    finish_transform_input(a_state, a_actions);
    emit_editor_action(a_actions, EditorActionKind::ReparentObject, a_child);
    a_actions.back().parentObjectId = a_parent;
}

/// @brief 同じ Object を落とした操作を除き、ドロップを親変更の要求にする
void accept_parent_drop(EditorUiState &a_state, std::vector<EditorAction> &a_actions, std::string_view a_parent)
{
    if (ImGui::BeginDragDropTarget())
    {
        const auto *payload = ImGui::AcceptDragDropPayload(k_hierarchyDragType);
        if (payload && payload->IsDelivery() && payload->DataSize == 36)
        {
            const std::string_view child(static_cast<const char *>(payload->Data), payload->DataSize);
            if (child != a_parent)
            {
                request_reparent(a_state, a_actions, child, a_parent);
            }
        }
        ImGui::EndDragDropTarget();
    }
}

/// @brief 同じ行に名前の一時入力を置き、Enter で一度だけ変更を要求する
void draw_name_input(const SceneObjectDescriptor &a_object, EditorUiState &a_state,
                     std::vector<EditorAction> &a_actions)
{
    auto &input = a_state.hierarchy;
    if (input.shouldFocusName)
    {
        ImGui::SetKeyboardFocusHere();
        input.shouldFocusName = false;
    }
    ImGui::SetNextItemWidth(-1);
    if (ImGui::InputText("##ObjectName", input.name.data(), input.name.size(),
                         ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll))
    {
        if (a_object.name != input.name.data())
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, EditorActionKind::RenameObject, a_object.objectId);
            a_actions.back().objectName = input.name.data();
        }
        input.renameId.clear();
    }
    else if (ImGui::IsItemDeactivated() || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        input.renameId.clear();
    }
}

/// @brief 複数選択や親を消すときは子孫を含むことを示し、同じ Scene の要求を一度だけ送る
void draw_delete_confirmation(const EditorUiContext &a_context, EditorUiState &a_state,
                              std::vector<EditorAction> &a_actions, bool a_shouldOpen)
{
    const auto *title = a_context.text("Delete object and children###DeleteHierarchy",
                                       "オブジェクトと子を削除###DeleteHierarchy");
    if (a_shouldOpen)
    {
        ImGui::OpenPopup(k_deleteHierarchyPopup);
    }
    if (ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        EditorPopupScope popup;
        auto &id = a_state.hierarchy.deleteId;
        if (id.empty())
        {
            ImGui::CloseCurrentPopup();
            return;
        }
        ImGui::TextUnformatted(a_state.hierarchy.deleteSelection
            ? a_context.text("Delete all selected objects and their children?",
                             "選択したすべてのオブジェクトとその子を削除しますか？")
            : a_context.text("Delete this object and all of its children?",
                             "このオブジェクトとすべての子を削除しますか？"));
        const bool confirmed = ImGui::Button(a_context.text("Delete", "削除###Delete"));
        ImGui::SameLine();
        if (confirmed)
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, EditorActionKind::DeleteObject, id);
            a_actions.back().deleteSelection = a_state.hierarchy.deleteSelection;
        }
        if (ImGui::Button(a_context.text("Cancel", "キャンセル###Cancel")) || confirmed ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            id.clear();
            ImGui::CloseCurrentPopup();
        }
    }
}

} // namespace

/// @brief Hierarchy の行を表示し、選択や削除を EditorAction に変換する
void draw_object_list(const SceneDocument *a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                      std::vector<EditorAction> &a_actions)
{
    const auto *viewport = ImGui::GetMainViewport();
    const float width = (std::max)(a_context.displayWidth, 1.0f);
    const float height = (std::max)(a_context.displayHeight, 1.0f);
    const float top = editor_panel_top();
    const float leftWidth = (std::min)(240.0f, width * 0.22f);
    set_initial_panel(viewport->WorkPos.x, top, leftWidth,
                      (std::max)(height - (top - viewport->Pos.y) - 32 - a_context.reservedBottomHeight, 64.0f));
    PanelScope panel(hierarchy_panel_title(a_context), ImGuiWindowFlags_NoCollapse);
    if (!panel.is_visible())
    {
        return;
    }
    auto &input = a_state.hierarchy;
    const auto revision = a_document ? a_document->revision() : 0;
    const bool canEdit = !a_context.isPlaying && !a_context.isPlayBusy;
    if (input.document != a_document || input.revision != revision || !canEdit)
    {
        input = {};
        input.document = a_document;
        input.revision = revision;
    }
    auto blankStart = ImGui::GetCursorScreenPos();
    const float contentWidth = ImGui::GetContentRegionAvail().x;
    if (!a_document || !a_context.isProjectOpen)
    {
        input.deleteId.clear();
        draw_delete_confirmation(a_context, a_state, a_actions, false);
        draw_empty_rows(blankStart, contentWidth, 0);
        ImGui::TextUnformatted(a_context.text("No project open", "プロジェクト未選択"));
        return;
    }
    if (a_document->is_prefab())
    {
        const EditorDisabledScope disabled(!canEdit || !a_context.canManageAssets);
        if (!a_context.prefabTrail.empty())
        {
            // ファイル名は表示だけに使い、同名の原本も完全パスで開き分ける
            const auto &trail = a_context.prefabTrail;
            const auto back = [&](const char *a_label, const Path &a_path)
            {
                if (ImGui::SmallButton(a_label))
                {
                    finish_transform_input(a_state, a_actions);
                    emit_editor_action(a_actions, EditorActionKind::OpenAssetScene);
                    a_actions.back().assetPath = a_path;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("%s", a_path.utf8().c_str());
                }
            };
            back(a_context.text("Back", "戻る"), trail.back().file);
            if (trail.size() > 1 && trail.front().file.extension() == ".cuescene")
            {
                ImGui::SameLine();
                back(a_context.text("Back to Scene", "Scene に戻る"), trail.front().file);
            }
        }
        std::string breadcrumb;
        for (const auto &location : a_context.prefabTrail)
        {
            breadcrumb += location.file.filename() + " > ";
        }
        breadcrumb += a_document->file()->filename();
        ImGui::TextWrapped("%s%s", breadcrumb.c_str(), a_document->is_dirty() ? " *" : "");
        blankStart = ImGui::GetCursorScreenPos();
    }
    if (canEdit && std::ranges::any_of(a_document->scene().descriptor().objects, [](const auto &a_item)
                                       { return a_item.prefabLink && a_item.prefabLink->baseline; }))
    {
        const EditorDisabledScope disabled(!a_context.canManageAssets);
        if (ImGui::SmallButton(a_context.text("Update all Prefabs", "全 Prefab を更新")))
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, EditorActionKind::UpdateAllPrefabs);
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", a_context.text("Keep overrides in this document. Undo once to revert.",
                "このファイルの配置差分を保って更新します。1 回の Undo で元に戻せます。"));
        }
        blankStart = ImGui::GetCursorScreenPos();
    }
    const bool showPlay = a_context.isPlaying && a_context.playScene;
    const auto selected = a_context.playSelection.value_or(a_document->selected_object_id());
    const bool hasMultiple = !showPlay && !a_document->secondary_selection().empty();
    if (showPlay && (a_context.isMainCameraMissing || a_context.hasUnavailableIbl))
    {
        if (a_context.isMainCameraMissing)
        {
            ImGui::TextWrapped("%s", a_context.text("Game View has no active main camera.",
                                                    "有効な主カメラがないためゲームビューを描画できません。"));
        }
        if (a_context.hasUnavailableIbl)
        {
            ImGui::TextWrapped("%s", a_context.text("IBL unavailable. Check the environment map and log.",
                                                    "IBL を使用できません。環境マップとログを確認してください。"));
        }
        blankStart = ImGui::GetCursorScreenPos();
    }
    if (hasMultiple)
    {
        ImGui::Text(a_context.text("%zu selected (Inspector edits the active object)", "%zu 件選択中（主選択のみ編集）"),
                    a_document->secondary_selection().size() + 1);
        blankStart = ImGui::GetCursorScreenPos();
    }
    // 行の背景には Theme の交互色を使い、選択と Hover はその上に Selectable で描く
    constexpr auto k_rowTableFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_NoSavedSettings |
                                     ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_NoPadInnerX;
    const auto &scene = a_document->scene();
    const auto &objects = showPlay ? a_context.playScene->objects : scene.descriptor().objects;
    std::size_t visibleRows = 0;
    bool shouldConfirmDelete = false;
    const bool hasTable = !objects.empty() && ImGui::BeginTable("HierarchyRows", 1, k_rowTableFlags);
    if (hasTable)
    {
        struct TableScope final
        {
            /// @brief Label や EditorAction の確保に失敗しても Table Stack を閉じる
            ~TableScope()
            {
                ImGui::EndTable();
            }
        } table;

        // 子と兄弟の位置を定義順に記録し、深い Scene も明示 Stack で表示する
        const auto parents = showPlay ? a_context.playParents : scene.parents();
        const auto count = objects.size();
        std::vector<std::size_t> firstChild(count + 1, count);
        std::vector<std::size_t> nextSibling(count, count);
        for (std::size_t index = count; index-- > 0;)
        {
            const auto parent = parents.empty() ? count : parents[index].value_or(count);
            nextSibling[index] = firstChild[parent];
            firstChild[parent] = index;
        }
        struct Entry final
        {
            std::size_t index;
            std::size_t depth;
        };
        std::vector<Entry> pending{{firstChild[count], 0}};
        // ImGui の Tree Stack と独立させ、深い階層や名前入力中も同じ枝をつなぐ
        std::vector<ImVec2> branches;
        const auto &style = ImGui::GetStyle();
        const float branchOffset = ImGui::GetTreeNodeToLabelSpacing() * 0.5f;
        std::size_t group = 0;
        while (!pending.empty())
        {
            const auto [index, depth] = pending.back();
            pending.pop_back();
            // 同じ定義の複数実体を Hierarchy で区別する。先頭に来る親の添字は 0 とは限らない
            while (showPlay && group < a_context.playGroups.size() && index >= a_context.playGroups[group].first)
            {
                const auto &instance = a_context.playGroups[group];
                ImGui::TableNextColumn();
                ++visibleRows;
                ImGui::TextDisabled("%s  #%llu%s", instance.name.c_str(),
                                    static_cast<unsigned long long>(instance.ticket),
                                    group == 0 ? a_context.text("  (Active)", "  (環境)") : "");
                ++group;
            }
            if (nextSibling[index] != count)
            {
                pending.push_back({nextSibling[index], depth});
            }
            const auto &object = objects[index];
            const bool hasChildren = firstChild[index] != count;
            ImGui::TableNextColumn();
            ++visibleRows;
            ImGui::PushID(object.objectId.c_str());
            const float indent = style.IndentSpacing * static_cast<float>(depth);
            if (depth != 0)
            {
                ImGui::Indent(indent);
            }

            const auto labelOrigin = ImGui::GetCursorScreenPos();
            bool isOpen = false;
            float bottomY = labelOrigin.y;
            const auto connect_to_parent = [&]
            {
                const auto topY = ImGui::GetItemRectMin().y;
                bottomY = ImGui::GetItemRectMax().y;
                if (depth != 0)
                {
                    draw_tree_branch(branches[depth - 1],
                                     {labelOrigin.x + style.FramePadding.x - style.ItemInnerSpacing.x,
                                      (topY + bottomY) * 0.5f});
                }
            };
            if (input.renameId == object.objectId)
            {
                draw_name_input(object, a_state, a_actions);
                // 入力中も現在の展開状態と子の表示を維持する
                isOpen = input.isRenamedNodeOpen;
                connect_to_parent();
            }
            else
            {
                const bool wasSelected = showPlay ? selected == object.objectId : a_document->is_selected(object.objectId);
                const bool isPrimary = selected == object.objectId;
                constexpr auto k_nodeFlags = ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_OpenOnArrow |
                                             ImGuiTreeNodeFlags_SpanFullWidth | ImGuiTreeNodeFlags_DefaultOpen;
                const auto flags = k_nodeFlags | (hasChildren ? 0 : ImGuiTreeNodeFlags_Leaf) |
                                   (wasSelected ? ImGuiTreeNodeFlags_Selected : 0);
                isOpen = ImGui::TreeNodeEx("##HierarchyObject", flags);
                connect_to_parent();
                const auto *tooltip =
                    ImGui::IsItemVisible() ? draw_object_label(object, a_context, labelOrigin) : nullptr;
                const bool toggle = ImGui::GetIO().KeyCtrl;
                auto selectionMode = toggle ? EditorSelectionMode::Toggle : EditorSelectionMode::Replace;
                bool requestedSelect = ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen() &&
                                       (toggle || !wasSelected || hasMultiple);
                const bool doubleClicked = ImGui::IsItemHovered() && !ImGui::IsItemToggledOpen() &&
                                           ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                bool requestedRename = canEdit && doubleClicked && !toggle;
                bool requestedDelete = false;
                bool requestedDeleteSelection = false;
                if (ImGui::BeginPopupContextItem())
                {
                    EditorPopupScope popup;
                    ImGui::SeparatorText(object.name.c_str());
                    if (ImGui::MenuItem(a_context.text("Select", "選択###Select"), nullptr, false,
                                        !wasSelected || hasMultiple))
                    {
                        requestedSelect = true;
                        selectionMode = EditorSelectionMode::Replace;
                    }
                    if (hasChildren &&
                        ImGui::MenuItem(a_context.text("Select subtree", "子孫も選択###SelectSubtree")))
                    {
                        requestedSelect = true;
                        selectionMode = toggle ? EditorSelectionMode::AddSubtree : EditorSelectionMode::Subtree;
                    }
                    requestedRename |= ImGui::MenuItem(a_context.text("Rename", "名前を変更###Rename"),
                                                       nullptr, false, canEdit);
                    if (ImGui::MenuItem(a_context.text("Save as Prefab...", "Prefab として保存...###SaveAsPrefab"),
                                        nullptr, false, canEdit && a_context.canManageAssets))
                    {
                        finish_transform_input(a_state, a_actions);
                        emit_editor_action(a_actions, EditorActionKind::CreatePrefab, object.objectId);
                    }
                    if (object.parentObjectId &&
                        ImGui::MenuItem(a_context.text("Move to Root", "ルートへ移動###MoveToRoot"),
                                        nullptr, false, canEdit))
                    {
                        request_reparent(a_state, a_actions, object.objectId, {});
                    }
                    ImGui::Separator();
                    if (hasMultiple && wasSelected)
                    {
                        requestedDeleteSelection = ImGui::MenuItem(
                            a_context.text("Delete selection...", "選択をまとめて削除...###DeleteSelection"),
                            nullptr, false, canEdit);
                    }
                    requestedDelete =
                        ImGui::MenuItem(a_context.text("Delete", "削除###Delete"), nullptr, false, canEdit);
                }
                if ((canEdit || showPlay) && ImGui::BeginDragDropSource())
                {
                    ImGui::SetDragDropPayload(k_hierarchyDragType, object.objectId.data(), object.objectId.size());
                    ImGui::TextUnformatted(object.name.c_str());
                    ImGui::EndDragDropSource();
                }
                if (canEdit)
                {
                    accept_parent_drop(a_state, a_actions, object.objectId);
                }
                if (requestedDelete || requestedDeleteSelection)
                {
                    if (hasChildren || requestedDeleteSelection)
                    {
                        input.deleteSelection = requestedDeleteSelection;
                        input.deleteId = requestedDeleteSelection ? selected : std::string_view(object.objectId);
                        shouldConfirmDelete = true;
                    }
                    else
                    {
                        finish_transform_input(a_state, a_actions);
                        emit_editor_action(a_actions, EditorActionKind::DeleteObject, object.objectId);
                    }
                }
                else
                {
                    if (requestedSelect || (requestedRename && !isPrimary))
                    {
                        finish_transform_input(a_state, a_actions);
                        emit_editor_action(a_actions, EditorActionKind::SelectObject, object.objectId);
                        a_actions.back().selectionMode = requestedRename ? EditorSelectionMode::Replace : selectionMode;
                    }
                    if (requestedRename)
                    {
                        input.renameId = object.objectId;
                        input.name.fill(0);
                        std::memcpy(input.name.data(), object.name.data(), object.name.size());
                        input.shouldFocusName = true;
                        input.isRenamedNodeOpen = isOpen;
                    }
                }
                if (tooltip)
                {
                    ImGui::SetTooltip("%s", tooltip);
                }
            }
            if (isOpen && hasChildren)
            {
                branches.resize(depth + 1);
                branches[depth] = {std::trunc(labelOrigin.x + branchOffset), bottomY};
                pending.push_back({firstChild[index], depth + 1});
            }
            if (depth != 0)
            {
                ImGui::Unindent(indent);
            }
            ImGui::PopID();
        }

        const auto *payload = ImGui::GetDragDropPayload();
        if (canEdit && payload && payload->IsDataType(k_hierarchyDragType))
        {
            ImGui::TableNextColumn();
            ++visibleRows;
            ImGui::Selectable(a_context.text("Drop to move to root", "ここにドロップしてルートへ移動###RootDrop"));
            accept_parent_drop(a_state, a_actions, {});
        }
    }
    if (hasTable)
    {
        // Table が確定した高さを使い、Object 行の終わりから交互色をつなげる
        blankStart.y = ImGui::GetItemRectMax().y;
    }
    draw_empty_rows(blankStart, contentWidth, visibleRows);
    draw_delete_confirmation(a_context, a_state, a_actions, shouldConfirmDelete);
    if (ImGui::BeginPopupContextWindow("HierarchyActions",
                                       ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems))
    {
        EditorPopupScope popup;
        if (ImGui::MenuItem(a_context.text("Add Cube", "キューブを追加###Add Cube"), nullptr, false, canEdit))
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, EditorActionKind::AddCube);
        }
    }
}
} // namespace cue

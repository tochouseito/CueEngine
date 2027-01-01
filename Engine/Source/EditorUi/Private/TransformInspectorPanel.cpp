#include "EditorUiPanels.h"
#include "GameUiLabels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include <imgui_internal.h>

#include <Editor/EditorApplication.h>
#include <Scene/TransformMetadata.h>

namespace cue
{
void draw_inspector_field_label(std::string_view a_label)
{
    // 幅を狭めても入力欄を確保し、長い項目名は Hover で全文を確認できるようにする
    const auto position = ImGui::GetCursorScreenPos();
    const auto &style = ImGui::GetStyle();
    const float labelWidth = std::clamp(ImGui::GetContentRegionAvail().x * 0.38f, 0.0f, ImGui::GetFontSize() * 12.0f);
    ImGui::Dummy({labelWidth, ImGui::GetFrameHeight()});
    if (!a_label.empty() && ImGui::IsItemVisible())
    {
        const auto *end = a_label.data() + a_label.size();
        const float right = position.x + labelWidth;
        const ImVec2 textPosition{position.x, position.y + style.FramePadding.y};
        const auto textSize = ImGui::CalcTextSize(a_label.data(), end);
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), textPosition,
                                  {right, position.y + ImGui::GetFrameHeight()}, right, a_label.data(), end, &textSize);
        if (textSize.x > labelWidth &&
            ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip("%.*s", static_cast<int>(a_label.size()), a_label.data());
        }
    }
    ImGui::SameLine();
}

bool edit_inspector_scalar(const char *a_label, const char *a_id, float &a_value)
{
    draw_inspector_field_label(a_label);
    ImGui::SetNextItemWidth(-1.0f);
    return ImGui::InputFloat(a_id, &a_value, 0.0f, 0.0f, "%.6g", ImGuiInputTextFlags_EnterReturnsTrue);
}

bool edit_inspector_vector(const char *a_label, const char *a_id, math::float3 &a_value)
{
    std::array values{a_value.x, a_value.y, a_value.z};
    draw_inspector_field_label(a_label);
    ImGui::SetNextItemWidth(-1.0f);
    if (!ImGui::InputFloat3(a_id, values.data(), "%.6g", ImGuiInputTextFlags_EnterReturnsTrue))
    {
        return false;
    }
    a_value = {values[0], values[1], values[2]};
    return true;
}

namespace
{
/// @brief ImGui が保持する名前の下書きを Enter で確定し、正本へ一つの変更要求を送る
void draw_object_name(const SceneDocument &a_document, const SceneObjectDescriptor &a_object,
                      const EditorUiContext &a_context, EditorUiState &a_state,
                      std::vector<EditorAction> &a_actions)
{
    // Scene の名前は最大 256 Byte。編集中の値は InputText の ID ごとに保持される
    std::array<char, 257> name{};
    (void)std::string_view(a_object.name).copy(name.data(), name.size() - 1);
    const bool canEdit = !a_context.isPlaying && !a_context.isPlayBusy;
    const auto access = canEdit ? ImGuiInputTextFlags_None : ImGuiInputTextFlags_ReadOnly;
    ImGui::PushID(&a_document);
    ImGui::PushID(a_object.objectId.c_str());
    draw_inspector_field_label(a_context.text("Name", "名前"));
    ImGui::SetNextItemWidth(-1.0f);
    const bool submitted = ImGui::InputText("##InspectorObjectName", name.data(), name.size(),
                                            access | ImGuiInputTextFlags_EnterReturnsTrue |
                                                ImGuiInputTextFlags_AutoSelectAll);
    ImGui::PopID();
    ImGui::PopID();
    if (canEdit && submitted && a_object.name != name.data())
    {
        finish_transform_input(a_state, a_actions);
        emit_editor_action(a_actions, EditorActionKind::RenameObject, a_object.objectId);
        a_actions.back().objectName = name.data();
    }
}

/// @brief 長い参照 ID や複合値はセルの幅で切り、Hover で全体を表示する
void draw_prefab_value(const std::string &a_text)
{
    ImGui::TextUnformatted(a_text.c_str());
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
    {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 36.0f);
        ImGui::TextUnformatted(a_text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

/// @brief 右側の操作は確認画面を開くだけに留める。確認前の取消は履歴を作らない
void draw_prefab_overrides(const SceneDocument &a_document, const SceneObjectDescriptor &a_object, const Path &a_file,
                           const EditorUiContext &a_context, EditorUiState &a_state,
                           std::vector<EditorAction> &a_actions)
{
    const auto *popup = a_context.text("Prefab Overrides###PrefabOverrides", "Prefab の差分###PrefabOverrides");
    auto &summary = a_state.prefabOverrides;
    auto &pending = a_state.pendingPrefabEdit;
    const bool busy = !a_context.canManageAssets || a_context.isPlaying || a_context.isPlayBusy;
    {
        const EditorDisabledScope disabled(busy);
        if (ImGui::Button(a_context.text("Overrides...###Overrides", "差分と関連解除...###Overrides")))
        {
            finish_transform_input(a_state, a_actions);
            pending.reset();
            a_state.prefabSelection = a_object.objectId;
            a_state.prefabError.clear();
            auto result = inspect_prefab_overrides(a_document, a_object.objectId);
            if (result.has_value())
            {
                summary = result.take_value();
            }
            else
            {
                summary = {};
                a_state.prefabError = result.try_error()->operation;
            }
            ImGui::OpenPopup(popup);
        }
    }
    if (!ImGui::BeginPopupModal(popup, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        return;
    }
    const auto close = [&]
    {
        pending.reset();
        summary = {};
        ImGui::CloseCurrentPopup();
    };
    const auto &link = *a_object.prefabLink;
    const bool isBase = link.placementId == a_document.scene().descriptor().prefabBasePlacementId;
    const auto target = a_document.file() ? a_document.file()->filename() : a_document.scene().descriptor().name;
    ImGui::Text("%s  %s", a_context.text("Editing", "編集先"), target.c_str());
    ImGui::Text("%s  %s", isBase ? a_context.text("Base Prefab", "継承元") : a_context.text("Source Prefab", "配置元"),
                a_file.is_empty() ? link.prefabId.c_str() : a_file.filename().c_str());
    const bool available = link.baseline && !a_file.is_empty();
    if (!a_state.prefabError.empty() || busy || summary.revision != a_document.revision() ||
        link.placementId != summary.placementId || a_state.prefabSelection != a_object.objectId)
    {
        ImGui::TextUnformatted(
            a_state.prefabError.empty()
                ? a_context.text("Reopen to refresh the selection.", "状態が変わりました。差分を開き直してください。")
                : a_state.prefabError.c_str());
        if (ImGui::Button(a_context.text("Close", "閉じる")))
        {
            close();
        }
    }
    else if (pending)
    {
        if (pending->item)
        {
            const auto &row = summary.items[*pending->item];
            ImGui::Text("%s / %s", row.objectName.c_str(), row.field.c_str());
        }
        else if (pending->operation != PrefabOperation::Unpack)
        {
            ImGui::TextUnformatted(
                isBase ? a_context.text("All inherited overrides.", "継承元に対するすべての差分が対象です。")
                       : a_context.text("All changes except root placement transforms.",
                                        "ルートの配置姿勢を除くすべての差分が対象です。"));
        }
        if (pending->operation != PrefabOperation::Unpack)
        {
            // 追加した子を消す Revert と、削除した子を他の配置からも消す Apply を明示する
            std::size_t added = 0;
            std::size_t removed = 0;
            for (std::size_t i = 0; i < summary.items.size(); ++i)
            {
                if (!pending->item || *pending->item == i)
                {
                    added += summary.items[i].field == "Object.added";
                    removed += summary.items[i].field == "Object.removed";
                }
            }
            if (pending->operation == PrefabOperation::Revert)
            {
                std::swap(added, removed);
            }
            if (added || removed)
            {
                ImGui::Text(a_context.text("Object changes per placement: %zu added, %zu removed",
                                           "配置あたりのオブジェクト変更　追加 %zu 個、削除 %zu 個"),
                            added, removed);
            }
        }
        switch (pending->operation)
        {
        case PrefabOperation::Apply:
            ImGui::TextWrapped("%s", a_file.utf8().c_str());
            ImGui::Text(a_context.isEditingPrefab
                            ? a_context.text("Save the linked part and update %zu placements in this Prefab?",
                                             "部品の原本を保存し、編集中の Prefab 内の %zu 配置に反映しますか？")
                            : a_context.text("Save the Prefab and update %zu linked placements in this Scene?",
                                             "原本を保存し、この Scene 内の %zu 配置に反映しますか？"),
                        summary.linkedPlacements);
            ImGui::TextUnformatted(
                a_context.text("Other Scene files will not be edited.", "他の Scene ファイルは変更しません。"));
            break;
        case PrefabOperation::Revert:
            ImGui::TextUnformatted(
                isBase ? a_context.text("Restore values from the immediate base?", "直近の継承元の値に戻しますか？")
                       : a_context.text("Restore only this placement from its Prefab?",
                                        "この配置だけを原本の値に戻しますか？"));
            break;
        case PrefabOperation::Unpack:
            ImGui::Text(a_context.text("Unlink %zu objects in this placement and keep their values?",
                                       "この配置の %zu 個の値を保ち、関連を解除しますか？"),
                        summary.linkedObjects);
            break;
        }
        {
            const EditorDisabledScope disabled(!available && pending->operation != PrefabOperation::Unpack);
            if (ImGui::Button(a_context.text("Confirm###ConfirmPrefab", "実行###ConfirmPrefab")))
            {
                emit_editor_action(a_actions, EditorActionKind::EditPrefab, a_object.objectId);
                a_actions.back().assetPath = a_file;
                a_actions.back().prefabEdit = *pending;
                close();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(a_context.text("Cancel###CancelPrefab", "キャンセル###CancelPrefab")))
        {
            pending.reset();
        }
    }
    else
    {
        const auto choose = [&](PrefabOperation a_operation, std::optional<std::size_t> a_index = {})
        { pending = PrefabEdit{a_operation, summary.placementId, summary.revision, a_index}; };
        if (!available)
        {
            ImGui::TextUnformatted(isBase
                                       ? a_context.text("Restore the missing base Prefab before editing.",
                                                        "継承元の Prefab を復元してください。")
                                       : a_context.text("Missing source or baseline. Only Unpack is available.",
                                                        "原本または基準値を確認できないため、関連解除のみ可能です。"));
        }
        else if (summary.items.empty())
        {
            ImGui::TextUnformatted(a_context.text("No overrides.", "差分はありません。"));
        }
        else
        {
            const auto unit = ImGui::GetFontSize();
            const auto display = ImGui::GetIO().DisplaySize;
            const ImVec2 size{std::min(unit * 54, display.x * 0.92f), std::min(unit * 16, display.y * 0.55f)};
            if (ImGui::BeginTable("##PrefabDiff", 4,
                                  ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                      ImGuiTableFlags_ScrollY,
                                  size))
            {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn(a_context.text("Object / Field", "対象 / 項目"));
                ImGui::TableSetupColumn(isBase ? a_context.text("Inherited", "継承値") : a_context.text("Original (last sync)", "原本（同期時）"));
                ImGui::TableSetupColumn(isBase ? a_context.text("Variant", "派生値") : a_context.text("Current", "現在"));
                ImGui::TableSetupColumn(a_context.text("Action", "操作"), ImGuiTableColumnFlags_WidthFixed, unit * 10);
                ImGui::TableHeadersRow();
                for (std::size_t i = 0; i < summary.items.size(); ++i)
                {
                    const auto &row = summary.items[i];
                    ImGui::PushID(static_cast<int>(i));
                    ImGui::TableNextColumn();
                    draw_prefab_value(row.objectName + " / " + row.field);
                    ImGui::TableNextColumn();
                    draw_prefab_value(row.original);
                    ImGui::TableNextColumn();
                    draw_prefab_value(row.current);
                    ImGui::TableNextColumn();
                    if (!isBase)
                    {
                        const EditorDisabledScope disabled(row.isPlacementTransform);
                        if (ImGui::SmallButton(a_context.text("Apply", "反映")))
                        {
                            choose(PrefabOperation::Apply, i);
                        }
                        ImGui::SameLine();
                    }
                    if (ImGui::SmallButton(a_context.text("Revert", "元に戻す")))
                    {
                        choose(PrefabOperation::Revert, i);
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            if (!isBase)
            {
                ImGui::TextUnformatted(a_context.text("Root transforms can only be reverted per field.",
                                                      "ルートの姿勢は項目ごとの復元のみ可能です。"));
            }
            const EditorDisabledScope disabled(
                std::ranges::all_of(summary.items, &PrefabDifference::isPlacementTransform));
            if (!isBase)
            {
                if (ImGui::Button(a_context.text("Apply All###ApplyAll", "すべて反映###ApplyAll")))
                {
                    choose(PrefabOperation::Apply);
                }
                ImGui::SameLine();
            }
            if (ImGui::Button(a_context.text("Revert All###RevertAll", "すべて元に戻す###RevertAll")))
            {
                choose(PrefabOperation::Revert);
            }
            ImGui::SameLine();
        }
        if (!isBase)
        {
            if (ImGui::Button(a_context.text("Unpack###Unpack", "関連解除###Unpack")))
            {
                choose(PrefabOperation::Unpack);
            }
            ImGui::SameLine();
        }
        if (ImGui::Button(a_context.text("Close###CloseOverrides", "閉じる###CloseOverrides")))
        {
            close();
        }
    }
    ImGui::EndPopup();
}

/// @brief 配置元のファイル名を表示し、見つからない場合も保存済み ID を確認できるようにする
void draw_prefab_source(const SceneDocument &a_document, const SceneObjectDescriptor &a_object,
                        const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    if (!a_object.prefabLink && !a_object.prefabSourceId)
    {
        return;
    }

    const auto &id = a_object.prefabLink ? a_object.prefabLink->prefabId : *a_object.prefabSourceId;
    const auto source =
        std::ranges::find_if(a_context.scriptReferences, [&](const auto &a_choice)
                             { return a_choice.kind == ScriptPropertyKind::Prefab && a_choice.id == id; });
    const bool isMissing = source == a_context.scriptReferences.end();
    const bool isBase = a_object.prefabLink &&
                        a_document.scene().descriptor().prefabBasePlacementId == a_object.prefabLink->placementId;
    draw_inspector_field_label(isBase ? a_context.text("Base Prefab", "継承元 Prefab")
                                      : a_context.text("Source Prefab", "配置元Prefab"));
    ImGui::TextUnformatted(isMissing ? a_context.text("Missing Prefab", "Prefab が見つかりません")
                                     : source->name.c_str());
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
    {
        ImGui::BeginTooltip();
        ImGui::Text("Prefab ID: %s", id.c_str());
        if (a_object.prefabLink)
        {
            const auto &link = *a_object.prefabLink;
            ImGui::Text("%s: %s", a_context.text("Placement", "配置 ID"), link.placementId.c_str());
            ImGui::Text("%s: %s", a_context.text("Source Object", "元の Object"), link.sourceObjectId.c_str());
            ImGui::Text("%s: %s", a_context.text("Placed Object", "配置先 Object"), a_object.objectId.c_str());
        }
        ImGui::EndTooltip();
    }
    if (!a_object.prefabLink)
    {
        ImGui::TextWrapped("%s",
                           a_context.text("Legacy placement. Source element IDs are unknown. Scene values are kept.",
                                          "旧形式の配置です。元の要素と照合できないため Scene の値を保持します。"));
        return;
    }
    const bool unique =
        std::ranges::count_if(a_context.scriptReferences, [&](const auto &a_choice)
                              { return a_choice.kind == ScriptPropertyKind::Prefab && a_choice.id == id; }) == 1;
    draw_prefab_overrides(a_document, a_object, unique ? source->path : Path{}, a_context, a_state, a_actions);
    if (!a_object.prefabLink->baseline)
    {
        ImGui::TextWrapped("%s", a_context.text("No original values. This placement cannot be updated safely.",
                                                "配置時の基準値がないため、この配置は更新できません。"));
        return;
    }
    if (isMissing)
    {
        return;
    }
    if (!unique)
    {
        ImGui::TextWrapped("%s",
                           a_context.text("Duplicate Prefab ID. Update blocked.", "配置元の ID が重複しています。"));
        return;
    }
    const EditorDisabledScope disabled(!a_context.canManageAssets || a_context.isPlaying || a_context.isPlayBusy ||
                                       source->path.is_empty());
    if (ImGui::Button(isBase ? a_context.text("Edit base Prefab", "継承元を編集")
                             : a_context.text("Edit source Prefab", "配置元を編集")))
    {
        finish_transform_input(a_state, a_actions);
        emit_editor_action(a_actions, EditorActionKind::OpenAssetScene);
        a_actions.back().assetPath = source->path;
    }
    if (ImGui::Button(isBase ? a_context.text("Update from base Prefab", "継承元から更新")
                      : a_context.isEditingPrefab
                          ? a_context.text("Update linked parts in this Prefab", "この Prefab 内の同じ部品を更新")
                          : a_context.text("Update all in this Scene", "この Scene 内の同じ Prefab を更新")))
    {
        finish_transform_input(a_state, a_actions);
        emit_editor_action(a_actions, EditorActionKind::UpdatePrefab, a_object.objectId);
        a_actions.back().assetPath = source->path;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
    {
        ImGui::SetTooltip(
            "%s", a_context.text(
                      "Keep local edits. Only linked placements with original values are updated. Save separately.",
                      "個別の編集を保ち、基準値がある配置だけを更新します。保存は別途行ってください。"));
    }
}

struct TransformFieldStyle
{
    std::string_view label;
    float speed;
};

/// @brief 表示名と Drag の感度を保存用の Field ID から引く
[[nodiscard]] TransformFieldStyle transform_field_style(std::string_view a_id, const EditorUiContext &a_context)
{
    if (a_id == k_transformPositionId)
    {
        return {a_context.text("Position", "位置"), 0.01f};
    }
    if (a_id == k_transformRotationId)
    {
        return {a_context.text("Rotation (degrees)", "回転（度）"), 0.5f};
    }
    if (a_id == k_transformScaleId)
    {
        return {a_context.text("Scale", "スケール"), 0.01f};
    }
    return {a_id, 0.01f};
}

/// @brief 入力中の角度を上書きしないよう、正本の同期時だけ Quaternion を Euler 度表示に変換する
void synchronize_rotation_input(const math::floatTransform &a_transform, math::float3 &a_degrees)
{
    const auto field = std::ranges::find_if(k_transformFields, [](const TransformFieldMetadata &a_field)
                                           { return a_field.property.id == k_transformRotationId; });
    if (field == k_transformFields.end())
    {
        return;
    }
    const auto value = field->read(a_transform);
    if (const auto *quaternion = std::get_if<math::floatQuaternion>(&value))
    {
        const auto euler = math::euler_xyz(*quaternion);
        if (const auto *radians = euler.try_value())
        {
            a_degrees = {math::radians_to_degrees(radians->x), math::radians_to_degrees(radians->y),
                         math::radians_to_degrees(radians->z)};
        }
    }
}

struct TransformFieldInput
{
    math::float3 values;
    ImGuiID id;
    bool changed;
    bool activated;
    bool deactivated;
};

/// @brief Authoring と Play が同じ Field の表示と ImGui の操作境界を使う
[[nodiscard]] TransformFieldInput read_transform_input(const TransformFieldMetadata &a_field,
                                                       const EditorUiContext &a_context,
                                                       const math::floatTransform &a_transform,
                                                       const math::float3 &a_rotationDegrees, const char *a_inputLabel)
{
    const auto id = a_field.property.id;
    const auto style = transform_field_style(id, a_context);
    const auto fieldValue = a_field.read(a_transform);
    const auto *vector = std::get_if<math::float3>(&fieldValue);
    const auto &displayed = vector ? *vector : a_rotationDegrees;
    float values[] = {displayed.x, displayed.y, displayed.z};
    ImGui::PushID(id.data(), id.data() + id.size());
    draw_inspector_field_label(style.label);
    ImGui::SetNextItemWidth(-1);
    // 数値入力中の有効値も Draft へ反映し、Enter 前の Close でも未保存状態を検出できるようにする
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true);
    const bool changed =
        ImGui::DragFloat3(a_inputLabel, values, style.speed, 0, 0, "%.3f", ImGuiSliderFlags_ColorMarkers);
    ImGui::PopItemFlag();
    const TransformFieldInput input{{values[0], values[1], values[2]}, ImGui::GetItemID(), changed,
                                    ImGui::IsItemActivated(), ImGui::IsItemDeactivated()};
    ImGui::PopID();
    return input;
}

/// @brief 回転だけを Euler 度から Quaternion に戻し、登録された型付き Writer を通す
[[nodiscard]] bool write_transform_input(const TransformFieldMetadata &a_field, math::floatTransform &a_transform,
                                         const math::float3 &a_values)
{
    if (a_field.property.kind == PropertyValueKind::Quaternion)
    {
        const math::float3 radians{math::degrees_to_radians(a_values.x), math::degrees_to_radians(a_values.y),
                                   math::degrees_to_radians(a_values.z)};
        auto rotation = math::rotation_euler_xyz(radians);
        return rotation.has_value() && a_field.write(a_transform, transformFieldValue{rotation.take_value()});
    }
    return a_field.write(a_transform, transformFieldValue{a_values});
}

/// @brief 選択と Revision が変わった時だけ正本から表示 Buffer を作り直す
void synchronize_input(const SceneDocument &a_document, EditorUiState &a_state, const SceneObjectDescriptor *a_object)
{
    const auto selected = a_document.selected_object_id();
    if (!a_state.needsSync && a_state.selectedId == selected &&
        (a_state.hasEdit || a_state.sourceRevision == a_document.revision()))
    {
        return;
    }
    if (a_state.selectedId != selected)
    {
        a_state.hasInvalidRotationInput = false;
    }
    a_state.selectedId = selected;
    a_state.sourceRevision = a_document.revision();
    a_state.needsSync = false;
    if (!a_object || !a_object->transform)
    {
        return;
    }
    a_state.transform = *a_object->transform;
    synchronize_rotation_input(a_state.transform, a_state.rotationDegrees);
}

/// @brief 1 回の Drag / 数値入力を Begin → Preview → Commit の要求へ変換する
void edit_transform_field(EditorUiState &a_state, std::vector<EditorAction> &a_actions, const EditorUiContext &a_context,
                          const TransformFieldMetadata &a_field, int a_fieldIndex, bool a_isCancelling)
{
    const auto input = read_transform_input(a_field, a_context, a_state.transform, a_state.rotationDegrees, "##Value");
    // Widget 自身には Escape の復元と Deactivate を完了させ、外部操作は Cancel だけにまとめる
    if (a_isCancelling)
    {
        return;
    }
    if (input.activated || (input.changed && !a_state.hasEdit))
    {
        finish_transform_input(a_state, a_actions);
        emit_editor_action(a_actions, EditorActionKind::BeginTransformEdit, a_state.selectedId);
        a_state.hasEdit = true;
        a_state.activeField = a_fieldIndex;
        a_state.activeInputId = input.id;
        a_state.needsSync = false;
    }
    if (input.changed)
    {
        const bool canPreview = write_transform_input(a_field, a_state.transform, input.values);
        if (a_field.property.kind == PropertyValueKind::Quaternion)
        {
            a_state.hasInvalidRotationInput = !canPreview;
            // 不正な回転入力では直前の有効な角度を保持する
            if (canPreview)
            {
                a_state.rotationDegrees = input.values;
            }
        }
        if (canPreview)
        {
            emit_editor_action(a_actions, EditorActionKind::PreviewTransform, a_state.selectedId, a_state.transform);
        }
    }
    if (a_state.hasEdit && a_state.activeField == a_fieldIndex && input.deactivated)
    {
        finish_transform_input(a_state, a_actions);
    }
}

/// @brief Play の入力だけを更新し、Authoring Transaction を開始せず確定境界への要求を返す
void edit_play_transform_field(EditorUiState::PlayTransformInput &a_input, std::vector<EditorAction> &a_actions,
                               const EditorUiContext &a_context, const TransformFieldMetadata &a_field,
                               int a_fieldIndex, bool a_isCancelling)
{
    const auto input = read_transform_input(a_field, a_context, a_input.transform, a_input.rotationDegrees,
                                            "##PlayValue");
    if (a_isCancelling)
    {
        return;
    }
    if (input.activated || (input.changed && !a_input.hasEdit))
    {
        a_input.initial = a_input.transform;
        a_input.hasEdit = true;
        a_input.activeField = a_fieldIndex;
        a_input.activeInputId = input.id;
    }
    if (input.changed)
    {
        auto next = a_input.transform;
        if (write_transform_input(a_field, next, input.values) && next.to_matrix().has_value())
        {
            // 検証済みの入力だけを表示 Buffer と Play World へ反映する
            a_input.transform = next;
            if (a_field.property.kind == PropertyValueKind::Quaternion)
            {
                a_input.rotationDegrees = input.values;
            }
            emit_editor_action(a_actions, EditorActionKind::SetPlayTransform, a_input.objectId, next);
        }
    }
    if (a_input.hasEdit && a_input.activeField == a_fieldIndex && input.deactivated)
    {
        a_input.hasEdit = false;
        a_input.activeField = -1;
        a_input.activeInputId = 0;
    }
}

/// @brief 子 World の所有 Snapshot を表示し、入力中だけ値の再同期を抑止する
void draw_play_transform(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                         EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    auto &input = a_state.playTransform;
    if (input.session != a_context.playSessionId || input.objectId != a_object.objectId)
    {
        // 旧 Session / 選択の Scalar を新しい Object へ持ち越さない
        if (input.activeInputId && ImGui::GetActiveID() == input.activeInputId)
        {
            ImGui::ClearActiveID();
        }
        input = {};
        input.session = a_context.playSessionId;
        input.objectId = a_object.objectId;
    }
    if (!a_object.transform)
    {
        return;
    }
    if (!input.hasEdit)
    {
        input.transform = *a_object.transform;
        synchronize_rotation_input(input.transform, input.rotationDegrees);
    }
    const bool cancelInput = !a_context.isPlayBusy && input.hasEdit && input.activeInputId &&
                             ImGui::IsKeyPressed(ImGuiKey_Escape, ImGuiInputFlags_None, input.activeInputId);
    ImGui::PushID("PlayTransform");
    const auto session = std::to_string(a_context.playSessionId);
    ImGui::PushID(session.c_str());
    for (std::size_t index = 0; index < k_transformFields.size(); ++index)
    {
        const auto &field = k_transformFields[index];
        const EditorDisabledScope disabled(a_context.isPlayBusy || !field.property.access.isEditable);
        edit_play_transform_field(input, a_actions, a_context, field, static_cast<int>(index), cancelInput);
    }
    ImGui::PopID();
    ImGui::PopID();
    if (cancelInput)
    {
        emit_editor_action(a_actions, EditorActionKind::SetPlayTransform, input.objectId, input.initial);
        input.hasEdit = false;
        input.activeField = -1;
        input.activeInputId = 0;
    }
}
/// @brief 追加と割り当て変更で同じ Material 操作を使う。空の ID は既定 Material に戻す
void request_material(std::vector<EditorAction> &a_actions, std::string_view a_objectId,
                      std::string_view a_materialId, bool a_isDecal)
{
    EditorAction action;
    action.kind = EditorActionKind::SetMaterial;
    action.objectId = a_objectId;
    action.materialAssetId = a_materialId;
    action.isDecal = a_isDecal;
    a_actions.push_back(std::move(action));
}

/// @brief 選択 Object が参照する Model の定義を当該 Frame 中だけ借用する
const ModelAsset *material_model(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context)
{
    if (!a_object.mesh)
    {
        return nullptr;
    }
    const auto model = std::ranges::find(a_context.models, a_object.mesh->assetId, &ModelAsset::assetId);
    return model != a_context.models.end() ? &*model : nullptr;
}

/// @brief 読み込まれた Model の Clip 名を示し、選ばれた Clip 番号を保存値へ渡す
[[nodiscard]] bool select_animation_clip(const EditorUiContext &a_context, const char *a_id,
                                        std::optional<std::uint16_t> &a_value, bool a_allowNone)
{
    const auto clips = a_context.selectedModelClips;
    const auto *none = a_context.text("None", "なし");
    const auto *preview = none;
    if (a_value)
    {
        preview = *a_value < clips.size() ? clips[*a_value].name.c_str()
                                         : a_context.text("Missing Clip", "クリップなし");
    }
    if (!ImGui::BeginCombo(a_id, preview))
    {
        return false;
    }
    bool changed = false;
    if (a_allowNone && ImGui::Selectable(none, !a_value))
    {
        changed = a_value.has_value();
        a_value.reset();
    }
    for (std::size_t index = 0; index < clips.size(); ++index)
    {
        const auto fallback = std::to_string(index + 1);
        EditorIdScope clipId(fallback.c_str());
        const auto &text = clips[index].name.empty() ? fallback : clips[index].name;
        if (ImGui::Selectable(text.c_str(), a_value == static_cast<std::uint16_t>(index)))
        {
            changed = a_value != index;
            a_value = static_cast<std::uint16_t>(index);
        }
    }
    ImGui::EndCombo();
    return changed;
}

/// @brief 連続ドラッグでは数値を UI に保持し、終了時だけ Scene 再構築と Undo 登録を要求する
bool drag_animation_value(EditorUiState &a_state, const char *a_label, float *a_value, float a_speed,
                          float a_min, float a_max, const char *a_format, ImGuiSliderFlags a_flags)
{
    const auto id = ImGui::GetID(a_label);
    const bool pending = a_state.animationInputId == id;
    float value = pending ? a_state.animationInputValue : *a_value;
    const bool changed = ImGui::DragFloat(a_label, &value, a_speed, a_min, a_max, a_format, a_flags);
    if (ImGui::IsItemActive())
    {
        a_state.animationInputId = id;
        a_state.animationInputValue = value;
        return false;
    }
    if (pending)
    {
        a_state.animationInputId = 0;
    }
    if ((!changed && (!pending || !ImGui::IsItemDeactivatedAfterEdit())) || value == *a_value)
    {
        return false;
    }
    *a_value = value;
    return true;
}

/// @brief 親より後に子が並ぶ Mesh の順番を保ち、選択した骨から下の部分木をまとめて選ぶ
bool edit_animation_mask(const EditorUiContext &a_context, EditorUiState &a_state, AnimationLayer &a_layer)
{
    const auto joints = a_context.selectedModelJoints;
    if (joints.empty())
    {
        return false;
    }
    bool changed = false;
    const auto jointLabel = [&joints](std::size_t a_joint)
    {
        return std::to_string(a_joint) + " " + joints[a_joint].name;
    };
    draw_inspector_field_label(a_context.text("Mask", "マスク"));
    const auto *whole = a_context.text("Full body", "全身");
    if (ImGui::BeginCombo("##Mask", a_layer.mask.empty() ? whole : a_context.text("Custom", "部分指定")))
    {
        if (ImGui::Selectable(whole, a_layer.mask.empty()))
        {
            a_layer.mask.clear();
            changed = true;
        }
        for (std::size_t index = 0; index < joints.size(); ++index)
        {
            if (ImGui::Selectable(jointLabel(index).c_str()))
            {
                a_layer.mask.assign(joints.size(), 0.0f);
                a_layer.mask[index] = 1.0f;
                for (auto child = index + 1; child < joints.size(); ++child)
                {
                    const auto parent = joints[child].parent;
                    if (parent >= 0 && static_cast<std::size_t>(parent) < child)
                    {
                        a_layer.mask[child] = a_layer.mask[static_cast<std::size_t>(parent)];
                    }
                }
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    if (!a_layer.mask.empty() && a_layer.mask.size() != joints.size())
    {
        ImGui::TextUnformatted(a_context.text("Reselect mask for this skeleton", "骨格が異なります。マスクを再選択してください"));
    }
    else if (ImGui::TreeNode(a_context.text("Joint weights", "骨ごとの影響度")))
    {
        for (std::size_t index = 0; index < joints.size(); ++index)
        {
            const auto label = jointLabel(index);
            EditorIdScope jointId(label.c_str());
            float weight = a_layer.mask.empty() ? 1.0f : a_layer.mask[index];
            draw_inspector_field_label(label);
            if (drag_animation_value(a_state, "##Joint", &weight, 0.01f, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp))
            {
                if (a_layer.mask.empty())
                {
                    a_layer.mask.assign(joints.size(), 1.0f);
                }
                a_layer.mask[index] = weight;
                changed = true;
            }
        }
        ImGui::TreePop();
    }
    return changed;
}

/// @brief 後ろの Layer を優先する順に表示し、確定した変更だけを Scene の Undo 対象にする
bool draw_animation_layers(const EditorUiContext &a_context, EditorUiState &a_state, AnimationPlayback &a_animation)
{
    if (!ImGui::TreeNode(a_context.text("Animation layers", "アニメーションレイヤー")))
    {
        return false;
    }
    auto layers = a_animation.layers ? *a_animation.layers : AnimationLayers{};
    bool changed = false;
    for (std::size_t index = 0; index < layers.size(); ++index)
    {
        auto &layer = layers[index];
        const auto label = a_context.text("Layer ", "レイヤー ") + std::to_string(index + 1);
        if (!ImGui::TreeNode(label.c_str()))
        {
            continue;
        }
        std::optional clip = layer.clip;
        draw_inspector_field_label(a_context.text("Clip", "クリップ"));
        if (select_animation_clip(a_context, "##Clip", clip, false))
        {
            layer.clip = *clip;
            changed = true;
        }
        const auto field = [&](const char *a_label, const char *a_id, float &a_value, float a_max)
        {
            draw_inspector_field_label(a_label);
            changed = drag_animation_value(a_state, a_id, &a_value, 0.01f, 0.0f, a_max, "%.3f",
                                           ImGuiSliderFlags_AlwaysClamp) || changed;
        };
        const auto clips = a_context.selectedModelClips;
        field(a_context.text("Start (s)", "開始位置（秒）"), "##Start", layer.startSeconds,
              clips[(std::min)(static_cast<std::size_t>(layer.clip), clips.size() - 1)].durationSeconds);
        field(a_context.text("Speed", "速度"), "##Speed", layer.speed, 16.0f);
        field(a_context.text("Weight", "影響度"), "##Weight", layer.weight, 1.0f);
        changed = ImGui::Checkbox(a_context.text("Additive", "加算"), &layer.isAdditive) || changed;
        ImGui::SameLine();
        if (ImGui::Checkbox(a_context.text("Loop", "ループ"), &layer.isLooping))
        {
            changed = true;
            if (layer.isLooping)
            {
                layer.isTriggered = false;
            }
        }
        if (!layer.isLooping)
        {
            field(a_context.text("Fade (s)", "出入り（秒）"), "##Fade", layer.fadeSeconds, 60.0f);
            changed = ImGui::Checkbox(a_context.text("Trigger from script", "スクリプトから開始"),
                                       &layer.isTriggered) || changed;
            if (layer.isTriggered)
            {
                float priority = static_cast<float>(layer.priority);
                field(a_context.text("Priority", "優先度"), "##Priority", priority, 65535.0f);
                layer.priority = static_cast<std::uint16_t>(priority);
                changed = ImGui::Checkbox(a_context.text("Allow interruption", "割り込み可"), &layer.canInterrupt) || changed;
            }
        }
        changed = edit_animation_mask(a_context, a_state, layer) || changed;
        if (index > 0 && ImGui::Button(a_context.text("Move up", "上へ")))
        {
            std::swap(layers[index - 1], layers[index]);
            changed = true;
        }
        if (ImGui::Button(a_context.text("Remove layer", "レイヤーを削除")))
        {
            layers.erase(layers.begin() + static_cast<std::ptrdiff_t>(index));
            changed = true;
            ImGui::TreePop();
            break;
        }
        ImGui::TreePop();
    }
    if (layers.size() < k_maxAnimationLayers && ImGui::Button(a_context.text("Add layer", "レイヤーを追加")))
    {
        layers.emplace_back();
        changed = true;
    }
    if (changed)
    {
        a_animation.layers = layers.empty() ? nullptr : std::make_shared<const AnimationLayers>(std::move(layers));
    }
    ImGui::TreePop();
    return changed;
}

/// @brief Clip の秒位置と Script に渡す ID を編集する。通過時の並び替えは再生側で行う
bool draw_animation_markers(const EditorUiContext &a_context, EditorUiState &a_state, SceneMeshDescriptor &a_mesh)
{
    if (!ImGui::TreeNode(a_context.text("Animation events", "アニメーションイベント")))
    {
        return false;
    }
    auto &markers = a_mesh.animationMarkers;
    bool changed = false;
    for (std::size_t index = 0; index < markers.size(); ++index)
    {
        EditorIdScope id(std::to_string(index).c_str());
        auto &marker = markers[index];
        std::optional clip = marker.clip;
        draw_inspector_field_label(a_context.text("Clip", "クリップ"));
        if (select_animation_clip(a_context, "##Clip", clip, false))
        {
            marker.clip = *clip;
            marker.seconds = (std::min)(marker.seconds, a_context.selectedModelClips[*clip].durationSeconds);
            changed = true;
        }
        if (marker.clip < a_context.selectedModelClips.size())
        {
            draw_inspector_field_label(a_context.text("Time (s)", "時刻（秒）"));
            changed = drag_animation_value(a_state, "##Time", &marker.seconds, 0.01f, 0.0f,
                a_context.selectedModelClips[marker.clip].durationSeconds, "%.3f", ImGuiSliderFlags_AlwaysClamp) || changed;
        }
        float eventId = static_cast<float>(marker.eventId);
        draw_inspector_field_label(a_context.text("Event ID", "イベント ID"));
        if (drag_animation_value(a_state, "##EventId", &eventId, 1.0f, 1.0f, 65535.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp))
        {
            marker.eventId = static_cast<std::uint16_t>(eventId);
            changed = true;
        }
        if (ImGui::Button(a_context.text("Remove event", "イベントを削除")))
        {
            markers.erase(markers.begin() + static_cast<std::ptrdiff_t>(index));
            changed = true;
            break;
        }
    }
    if (markers.size() < k_maxAnimationMarkers && ImGui::Button(a_context.text("Add event", "イベントを追加")))
    {
        markers.emplace_back();
        changed = true;
    }
    ImGui::TreePop();
    return changed;
}

/// @brief 実際の骨格から移動用 Joint と両足首を割り当てる。未設定時は従来のゲーム側移動を維持する
bool draw_animation_rig(const EditorUiContext &a_context, EditorUiState &a_state, AnimationPlayback &a_playback)
{
    const auto joints = a_context.selectedModelJoints;
    if (joints.empty() || !ImGui::TreeNode(a_context.text("Root motion & foot IK", "ルート移動・足の接地")))
    {
        return false;
    }
    AnimationRig rig = a_playback.rig ? *a_playback.rig : AnimationRig{};
    bool changed = false;
    const auto isAnkle = [&](std::size_t a_index)
    {
        const auto parent = joints[a_index].parent;
        return parent >= 0 && static_cast<std::size_t>(parent) < a_index && joints[parent].parent >= 0;
    };
    const auto select = [&](const char *a_label, std::optional<std::uint16_t> a_joint, bool a_ankle,
                            std::optional<std::uint16_t> a_excluded)
    {
        EditorIdScope id(a_label);
        draw_inspector_field_label(a_label);
        const auto *none = a_context.text("Off", "無効");
        const auto *current = a_joint && *a_joint < joints.size() ? joints[*a_joint].name.c_str() : none;
        if (ImGui::BeginCombo("##RigJoint", current))
        {
            if (!a_ankle && ImGui::Selectable(none, !a_joint))
            {
                a_joint.reset();
                changed = true;
            }
            for (std::size_t index = 0; index < joints.size(); ++index)
            {
                if (index == a_excluded || (a_ankle && !isAnkle(index)))
                {
                    continue;
                }
                const auto label = std::to_string(index) + " " + joints[index].name;
                if (ImGui::Selectable(label.c_str(), a_joint == index))
                {
                    a_joint = static_cast<std::uint16_t>(index);
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        return a_joint;
    };
    rig.rootMotion = select(a_context.text("Root motion", "移動用の骨"), rig.rootMotion, false, {});
    bool enabled = rig.ankles.has_value();
    if (ImGui::Checkbox(a_context.text("Foot IK", "足の接地"), &enabled))
    {
        if (enabled)
        {
            std::optional<std::uint16_t> first;
            for (std::size_t index = 0; index < joints.size(); ++index)
            {
                if (!isAnkle(index))
                {
                    continue;
                }
                if (first)
                {
                    rig.ankles = std::array{*first, static_cast<std::uint16_t>(index)};
                    break;
                }
                first = static_cast<std::uint16_t>(index);
            }
        }
        else
        {
            rig.ankles.reset();
        }
        changed = true;
    }
    if (rig.ankles)
    {
        auto &[left, right] = *rig.ankles;
        left = *select(a_context.text("Left ankle", "左足首"), left, true, right);
        right = *select(a_context.text("Right ankle", "右足首"), right, true, left);
        const auto field = [&](const char *a_label, float &a_value, float a_min, float a_max)
        {
            EditorIdScope id(a_label);
            draw_inspector_field_label(a_label);
            changed = drag_animation_value(a_state, "##RigValue", &a_value, 0.01f, a_min, a_max, "%.3f",
                                           ImGuiSliderFlags_AlwaysClamp) || changed;
        };
        field(a_context.text("Max step (m)", "最大段差（m）"), rig.stepHeight, 0.01f, 10.0f);
        field(a_context.text("Sole (m)", "足裏高さ（m）"), rig.soleHeight, 0.0f, 10.0f);
        field(a_context.text("Fade (s)", "接地遷移（秒）"), rig.fadeSeconds, 0.0f, 60.0f);
        field(a_context.text("Max slope", "最大傾斜（度）"), rig.maxSlopeDegrees, 0.0f, 89.0f);
    }
    if (changed)
    {
        a_playback.rig = rig.rootMotion || rig.ankles ? std::make_shared<const AnimationRig>(rig) : nullptr;
    }
    ImGui::TreePop();
    return changed;
}

/// @brief 転送元の動作を選択中の骨格へ移し、既存の Clip 選択と Scene View で確認可能にする
void draw_animation_retarget(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                             EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    const auto *target = material_model(a_object, a_context);
    if (!target || a_context.selectedModelJoints.empty() ||
        !ImGui::TreeNode(a_context.text("Retarget", "動作の転送")))
    {
        return;
    }
    const auto &data = a_context.retarget;
    const bool loaded = data && data->targetId == target->assetId;
    auto &profile = a_state.retarget;
    // 初回だけ完全一致する名前を候補にし、明示的に未割り当てにした編集を勝手に戻さない
    if (loaded && a_state.lastRetarget != data)
    {
        a_state.lastRetarget = data;
        profile = data->profile;
        if (profile.joints.empty())
        {
            for (const auto &joint : a_context.selectedModelJoints)
            {
                if (!joint.name.empty() && std::ranges::find(data->sourceJoints, joint.name) != data->sourceJoints.end())
                {
                    profile.joints.push_back({joint.name, joint.name});
                }
            }
        }
    }
    const auto source = std::ranges::find(a_context.models, profile.sourceModel, &ModelAsset::assetId);
    const std::string preview = loaded && source != a_context.models.end()
        ? std::string(source->source.utf8()) : std::string(a_context.text("None", "なし"));
    draw_inspector_field_label(a_context.text("Source", "転送元"));
    if (ImGui::BeginCombo("##RetargetSource", preview.c_str()))
    {
        for (const auto &model : a_context.models)
        {
            if (model.assetId != target->assetId && model.isSkinned &&
                ImGui::Selectable(std::string(model.source.utf8()).c_str(), loaded && model.assetId == profile.sourceModel))
            {
                emit_editor_action(a_actions, EditorActionKind::LoadAnimationRetarget, a_object.objectId);
                a_actions.back().assetPath = target->source;
                a_actions.back().retarget.emplace().sourceModel = model.assetId;
            }
        }
        ImGui::EndCombo();
    }
    if (loaded)
    {
        draw_inspector_field_label(a_context.text("Move scale", "移動倍率"));
        (void)drag_animation_value(a_state, "##MoveScale", &profile.translationScale,
                             0.01f, 0.001f, 1000.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        constexpr std::array axes{"X (deg)", "Y (deg)", "Z (deg)"};
        for (std::size_t i = 0; i < axes.size(); ++i)
        {
            EditorIdScope axisId(axes[i]);
            draw_inspector_field_label(axes[i]);
            (void)drag_animation_value(a_state, "##Axis", &profile.axisDegrees[i],
                                 0.5f, -180.0f, 180.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        }
        for (const auto &joint : a_context.selectedModelJoints)
        {
            EditorIdScope jointId(joint.name.c_str());
            const auto binding = std::ranges::find(profile.joints, joint.name, &AnimationJointBinding::target);
            const bool assigned = binding != profile.joints.end();
            const auto *none = a_context.text("Rest pose", "基準姿勢");
            const std::string selected = assigned ? binding->source : "";
            draw_inspector_field_label(joint.name.c_str());
            if (ImGui::BeginCombo("##Binding", assigned ? selected.c_str() : none))
            {
                if (ImGui::Selectable(none, !assigned) && assigned)
                {
                    profile.joints.erase(binding);
                }
                for (const auto &name : data->sourceJoints)
                {
                    if (ImGui::Selectable(name.c_str(), name == selected))
                    {
                        std::erase_if(profile.joints, [&](const AnimationJointBinding &a_pair)
                        {
                            return a_pair.target == joint.name;
                        });
                        profile.joints.push_back({name, joint.name});
                    }
                }
                ImGui::EndCombo();
            }
        }
        if (ImGui::Button(a_context.text("Save retargeted clips", "転送したクリップを保存")))
        {
            emit_editor_action(a_actions, EditorActionKind::SaveAnimationRetarget, a_object.objectId);
            a_actions.back().assetPath = target->source;
            a_actions.back().retarget = profile;
        }
    }
    ImGui::TreePop();
}

/// @brief Scene View の姿勢を見ながら、Play 開始時の Object 固有の再生条件を設定する
void draw_animation_inspector(const SceneDescriptor &a_scene, const SceneObjectDescriptor &a_object,
                              const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    draw_animation_retarget(a_object, a_context, a_state, a_actions);
    if (!a_context.selectedModelClips.empty() || a_object.mesh->controller)
    {
        draw_controller_reference(a_scene, a_object, a_context, a_state, a_actions);
    }
    if (a_context.selectedModelClips.empty())
    {
        return;
    }
    auto mesh = *a_object.mesh;
    auto animation = mesh.animation.value_or(AnimationPlayback{});
    ImGui::Separator();
    auto useLocomotion = mesh.locomotion.has_value() && !mesh.controller;
    bool locomotionChanged = false;
    if (!mesh.controller)
    {
        draw_inspector_field_label(a_context.text("Locomotion", "移動アニメーション"));
        locomotionChanged = ImGui::Checkbox("##Locomotion", &useLocomotion);
    }
    if (useLocomotion)
    {
        if (ImGui::Button(a_context.text("Animation Editor...", "アニメーションエディター...")))
        {
            a_state.isAnimationEditorVisible = true;
            ImGui::SetWindowFocus("Animation Editor###AnimationEditor");
        }
        auto locomotion = mesh.locomotion.value_or(AnimationLocomotion{});
        const auto clips = a_context.selectedModelClips;
        const std::array labels{a_context.text("Idle", "待機"), a_context.text("Walk", "歩行"),
                                a_context.text("Run", "走行")};
        for (std::size_t index = 0; index < labels.size(); ++index)
        {
            EditorIdScope stateId(labels[index]);
            auto &state = locomotion.clips[index];
            if (!mesh.locomotion && state >= clips.size())
            {
                state = static_cast<std::uint16_t>(clips.size() - 1);
            }
            std::optional<std::uint16_t> clip{state};
            draw_inspector_field_label(labels[index]);
            if (select_animation_clip(a_context, "##StateClip", clip, false))
            {
                state = *clip;
                locomotionChanged = true;
            }
        }
        draw_inspector_field_label(a_context.text("Walk at (m/s)", "歩行速度（m/s）"));
        locomotionChanged = drag_animation_value(a_state, "##WalkSpeed", &locomotion.walkSpeed, 0.01f, 0.01f,
                            std::nextafter(locomotion.runSpeed, 0.0f), "%.2f", ImGuiSliderFlags_AlwaysClamp) ||
                            locomotionChanged;
        draw_inspector_field_label(a_context.text("Run at (m/s)", "走行速度（m/s）"));
        locomotionChanged = drag_animation_value(a_state, "##RunSpeed", &locomotion.runSpeed, 0.01f,
                            std::nextafter(locomotion.walkSpeed, (std::numeric_limits<float>::max)()),
                            (std::numeric_limits<float>::max)(), "%.2f", ImGuiSliderFlags_AlwaysClamp) ||
                            locomotionChanged;
        draw_inspector_field_label(a_context.text("Blend Time (s)", "遷移時間（秒）"));
        locomotionChanged = drag_animation_value(a_state, "##LocomotionBlend", &locomotion.blendSeconds, 0.01f, 0.0f, 60.0f,
                            "%.3f", ImGuiSliderFlags_AlwaysClamp) || locomotionChanged;
        locomotionChanged = ImGui::Checkbox(a_context.text("Sync walk/run phase", "歩行・走行の位相を同期"),
                                             &locomotion.synchronizeStride) || locomotionChanged;
        if (is_valid_animation_locomotion(locomotion))
        {
            mesh.locomotion = locomotion;
        }
        else
        {
            locomotionChanged = false;
            ImGui::TextUnformatted(a_context.text("Check speed order in Animation Editor.",
                                                  "アニメーションエディターで速度の順序を確認してください。"));
        }
    }
    else
    {
        mesh.locomotion.reset();
    }
    if (locomotionChanged)
    {
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = mesh;
    }
    if (useLocomotion || mesh.controller)
    {
        const bool layersChanged = draw_animation_layers(a_context, a_state, animation);
        const bool rigChanged = draw_animation_rig(a_context, a_state, animation);
        if (draw_animation_markers(a_context, a_state, mesh) || layersChanged || rigChanged)
        {
            mesh.animation = animation;
            emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
            a_actions.back().componentValues = std::move(mesh);
        }
        return;
    }

    auto useCustom = mesh.animation.has_value();
    draw_inspector_field_label(a_context.text("Custom Playback", "個別再生"));
    bool changed = ImGui::Checkbox("##CustomPlayback", &useCustom);
    if (useCustom)
    {
        std::optional clip = animation.clip;
        draw_inspector_field_label(a_context.text("Clip", "クリップ"));
        if (select_animation_clip(a_context, "##AnimationClip", clip, false))
        {
            animation.clip = *clip;
            changed = true;
        }
        const auto &clips = a_context.selectedModelClips;
        const auto duration = clips[(std::min)(static_cast<std::size_t>(animation.clip), clips.size() - 1)].durationSeconds;
        draw_inspector_field_label(a_context.text("Start (s)", "開始位置（秒）"));
        if (drag_animation_value(a_state, "##AnimationStart", &animation.startSeconds, 0.01f, 0.0f, duration, "%.3f",
                             ImGuiSliderFlags_AlwaysClamp))
        {
            changed = true;
        }
        draw_inspector_field_label(a_context.text("Speed", "速度"));
        changed = drag_animation_value(a_state, "##AnimationSpeed", &animation.speed, 0.01f, 0.0f, 16.0f, "%.2f",
                                   ImGuiSliderFlags_AlwaysClamp) || changed;
        draw_inspector_field_label(a_context.text("Play on Start", "開始時に再生"));
        changed = ImGui::Checkbox("##AnimationPlay", &animation.isPlaying) || changed;
        draw_inspector_field_label(a_context.text("Loop", "ループ"));
        changed = ImGui::Checkbox("##AnimationLoop", &animation.isLooping) || changed;
        if (clips.size() > 1)
        {
            draw_inspector_field_label(a_context.text("Blend From", "遷移元"));
            changed = select_animation_clip(a_context, "##BlendFrom", animation.fromClip, true) || changed;
            if (animation.fromClip)
            {
                draw_inspector_field_label(a_context.text("Blend Time (s)", "遷移時間（秒）"));
                changed = drag_animation_value(a_state, "##BlendTime", &animation.transitionSeconds, 0.01f, 0.0f, 60.0f, "%.3f",
                                           ImGuiSliderFlags_AlwaysClamp) || changed;
            }
            else
            {
                animation.transitionSeconds = 0.0f;
            }
        }
        changed = draw_animation_layers(a_context, a_state, animation) || changed;
        changed = draw_animation_rig(a_context, a_state, animation) || changed;
        changed = draw_animation_markers(a_context, a_state, mesh) || changed;
    }
    if (changed)
    {
        mesh.animation = useCustom ? std::optional{animation} : std::nullopt;
        if (!useCustom)
        {
            mesh.animationMarkers.clear();
        }
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = std::move(mesh);
    }
}

/// @brief Slot の保存先は Object と Slot の永続 ID で指定する。空の Material ID は解除
void request_material_slot(std::vector<EditorAction> &a_actions, std::string_view a_objectId,
                           std::string_view a_slotId, std::string_view a_materialId)
{
    EditorAction action;
    action.kind = EditorActionKind::SetMaterialSlot;
    action.objectId = a_objectId;
    action.materialSlotId = a_slotId;
    action.materialAssetId = a_materialId;
    a_actions.push_back(std::move(action));
}

/// @brief Slot の差し替えとモデルの既定値から、実際に使う Material の編集を開く
void draw_material_edit_button(const EditorUiContext &a_context, EditorUiState &a_state, std::string_view a_id,
                               std::vector<EditorAction> &a_actions)
{
    if (a_id.empty())
    {
        return;
    }
    const auto material = std::ranges::find(a_context.materialAssets, a_id, &MaterialAsset::assetId);
    if (material != a_context.materialAssets.end() &&
        ImGui::SmallButton(a_context.text("Edit Material###EditMaterial", "マテリアルを編集###EditMaterial")))
    {
        begin_material_edit(a_context, a_state, *material, a_actions);
    }
}

/// @brief Model の既定割り当てを表示し、各 Slot の差し替えを独立して編集する
void draw_material_slot_inspector(const SceneObjectDescriptor &a_object, const ModelAsset *a_model,
                                  const EditorUiContext &a_context, EditorUiState &a_state,
                                  std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorDisabledScope disabled(!a_canEdit);
    const EditorIdScope objectId(a_object.objectId.c_str());
    const auto &overrides = a_object.materialSlotOverrides;
    const auto selector = a_object.mesh ? a_object.mesh->modelMeshIndex : std::nullopt;
    // 共有 Page の Slot のうち、この Node が使うものだけを編集欄に並べる
    const auto usesSlot = [&](std::string_view a_slot)
    {
        return !selector || (*selector < a_model->meshes.size() &&
            std::ranges::find(a_model->meshes[*selector].submeshes, a_slot, &ModelSubMesh::materialSlotId) !=
                a_model->meshes[*selector].submeshes.end());
    };
    if (a_model)
    {
        for (const auto &slot : a_model->materialSlots)
        {
            if (!usesSlot(slot.id))
            {
                continue;
            }
            const auto selected = std::ranges::find(overrides, slot.id, &SceneMaterialSlotOverride::slotId);
            const EditorIdScope slotId(slot.id.c_str());
            std::string defaultLabel(a_context.text("Model Default", "モデルの既定"));
            if (slot.materialAssetId)
            {
                const auto choice = std::ranges::find(a_context.materials, *slot.materialAssetId,
                                                       &EditorMaterialChoice::assetId);
                const auto &name = choice != a_context.materials.end() ? choice->name : *slot.materialAssetId;
                defaultLabel += " (" + name + ')';
            }
            draw_inspector_field_label(slot.name);
            ScriptPropertyValue value{"material", ScriptPropertyKind::Asset, 0, false,
                                      selected != overrides.end() ? selected->materialAssetId : std::string{}};
            if (draw_inspector_reference("##SlotMaterial", defaultLabel.c_str(), value, ScriptAssetKind::Material,
                                         {}, a_context, a_state, a_canEdit))
            {
                request_material_slot(a_actions, a_object.objectId, slot.id, value.text);
            }
            const std::string_view effective = value.text.empty()
                ? (slot.materialAssetId ? std::string_view(*slot.materialAssetId) : std::string_view{})
                : std::string_view(value.text);
            draw_material_edit_button(a_context, a_state, effective, a_actions);
        }
    }
    for (const auto &slot : overrides)
    {
        if (a_model && usesSlot(slot.slotId) &&
            std::ranges::find(a_model->materialSlots, slot.slotId, &ModelMaterialSlot::id) !=
                           a_model->materialSlots.end())
        {
            continue;
        }
        const EditorIdScope slotId(slot.slotId.c_str());
        // 再取り込みで Slot がなくなっても保存値を隠さず、任意で解除できるようにする
        draw_inspector_field_label(a_context.text("Missing Slot", "見つからないスロット"));
        if (ImGui::Button(a_context.text("Clear Override###ClearSlot", "差し替えを解除###ClearSlot")))
        {
            request_material_slot(a_actions, a_object.objectId, slot.slotId, {});
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip("%s", slot.slotId.c_str());
        }
    }
}

/// @brief Scene の Material 参照を表示し、停止中は Project 内の登録済み Material へ変更する
void draw_material_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                             EditorUiState &a_state, std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    if (!a_object.mesh && !a_object.material)
    {
        return;
    }
    const std::string_view id = a_object.material ? std::string_view(a_object.material->assetId) : std::string_view{};
    const auto found = std::ranges::find(a_context.materials, id, &EditorMaterialChoice::assetId);
    const char *defaultLabel = a_context.text("Default", "既定");
    const char *label = id.empty() ? defaultLabel
                         : found != a_context.materials.end() ? found->name.c_str()
                         : a_context.text("Missing Material", "マテリアルが見つかりません");
    draw_inspector_field_label(a_context.text("Material", "マテリアル"));
    if (a_context.isPlaying)
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextWrapped("%s", label);
        return;
    }
    const EditorDisabledScope disabled(!a_canEdit);
    EditorIdScope objectId(a_object.objectId.c_str());
    ScriptPropertyValue value{"material", ScriptPropertyKind::Asset, 0, false, std::string(id)};
    if (draw_inspector_reference("##Material", defaultLabel, value, ScriptAssetKind::Material, {}, a_context,
                                 a_state, a_canEdit))
    {
        request_material(a_actions, a_object.objectId, value.text, !a_object.mesh);
    }
    draw_material_edit_button(a_context, a_state, value.text, a_actions);
}

/// @brief 選択 Object の Component 候補を表示し、Host に編集要求だけを渡す
void draw_add_component(const SceneObjectDescriptor &a_object,
                        const EditorUiContext &a_context, bool a_isTransformEditing,
                        std::vector<EditorAction> &a_actions)
{
    // Object の選択が変わったときに、既に開いている Popup を別の Object に流用しない
    struct ObjectIdScope final
    {
        /// @brief Button と Popup を同じ Object ID に結び付ける
        explicit ObjectIdScope(const char *a_id) { ImGui::PushID(a_id); }
        /// @brief 早期 Return や Action 確保失敗でも Object ID を復元する
        ~ObjectIdScope() { ImGui::PopID(); }
    } objectId(a_object.objectId.c_str());
    ImGui::Spacing();
    const bool isDisabled = a_context.isPlaying || a_context.isPlayBusy || a_isTransformEditing ||
                            a_context.isUnsavedConfirmationRequested || a_context.isBuildConfirmationRequested;
    const EditorDisabledScope disabled(isDisabled);
    constexpr auto popupId = "##ComponentChoices";
    if (ImGui::Button(a_context.text("Add Component###AddComponent", "コンポーネントを追加###AddComponent"),
                      {-1.0f, 0.0f}))
    {
        ImGui::OpenPopup(popupId);
    }
    if (!ImGui::BeginPopup(popupId))
    {
        return;
    }
    const EditorPopupScope popup;
    if (isDisabled)
    {
        ImGui::CloseCurrentPopup();
        return;
    }

    const auto request = [&](EditorComponentKind a_kind)
    {
        emit_editor_action(a_actions, EditorActionKind::AddComponent, a_object.objectId);
        a_actions.back().component = a_kind;
    };
    if (!a_object.mesh && !a_object.material && ImGui::MenuItem(a_context.text("Mesh (Cube)", "メッシュ（キューブ）")))
    {
        request(EditorComponentKind::Mesh);
    }
    if (!a_object.camera && ImGui::MenuItem(a_context.text("Camera", "カメラ")))
    {
        request(EditorComponentKind::Camera);
    }
    if (!a_object.collider && ImGui::MenuItem(a_context.text("Collider", "コライダー")))
    {
        request(EditorComponentKind::Collider);
    }
    if (a_object.collider && !a_object.rigidBody && ImGui::MenuItem(a_context.text("Rigid Body", "剛体")))
    {
        request(EditorComponentKind::RigidBody);
    }
    if (!a_object.pointLight && ImGui::MenuItem(a_context.text("Point Light", "点光源")))
    {
        request(EditorComponentKind::PointLight);
    }
    if (!a_object.directionalLight && ImGui::MenuItem(a_context.text("Directional Light", "平行光源")))
    {
        request(EditorComponentKind::DirectionalLight);
    }
    if (!a_object.spotLight && ImGui::MenuItem(a_context.text("Spot Light", "スポットライト")))
    {
        request(EditorComponentKind::SpotLight);
    }
    if (!a_object.audioSource && ImGui::MenuItem(a_context.text("Audio Source", "音源")))
    {
        request(EditorComponentKind::AudioSource);
    }
    if (!a_object.effect && ImGui::MenuItem(a_context.text("Effect", "エフェクト")))
    {
        request(EditorComponentKind::Effect);
    }
    if (!a_object.line && ImGui::MenuItem(a_context.text("Line Renderer", "ラインレンダラー")))
    {
        request(EditorComponentKind::LineRenderer);
    }
    if (!a_object.navigation && ImGui::MenuItem(a_context.text("Navigation", "ナビゲーション")))
    {
        request(EditorComponentKind::Navigation);
    }
    if (!a_object.spline && ImGui::MenuItem(a_context.text("Spline", "スプライン")))
    {
        request(EditorComponentKind::Spline);
    }
    if (!a_object.gameUi && ImGui::MenuItem(a_context.text("Game UI", "ゲーム UI")))
    {
        request(EditorComponentKind::GameUi);
    }

    struct MenuScope final
    {
        /// @brief Action 確保失敗でも Submenu の Stack を戻す
        ~MenuScope() { ImGui::EndMenu(); }
    };
    const auto *model = material_model(a_object, a_context);
    const bool hasSlots = model && !model->materialSlots.empty();
    const char *materialLabel = a_object.mesh ? a_context.text("Material", "マテリアル")
                                              : a_context.text("Decal", "デカール");
    if (!hasSlots && !a_object.material &&
        ImGui::BeginMenu(materialLabel, a_context.canManageAssets && !a_context.materials.empty()))
    {
        const MenuScope menu;
        for (const auto &choice : a_context.materials)
        {
            ImGui::PushID(choice.assetId.c_str());
            const bool selected = ImGui::Selectable(choice.name.c_str());
            ImGui::PopID();
            if (selected)
            {
                request_material(a_actions, a_object.objectId, choice.assetId, !a_object.mesh);
            }
        }
    }
    const bool hasScripts = !a_context.scriptTypes.empty() || !a_context.scriptSources.empty();
    if (ImGui::BeginMenu(a_context.text("Script", "スクリプト"),
                         hasScripts && a_object.scripts.size() < k_maxScriptsPerObject))
    {
        const MenuScope menu;
        draw_script_type_choices(a_object, a_context, a_actions);
    }
    if (!hasScripts && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip("%s", a_context.text("Use Script > Build Scripts to load script types.",
                                               "「スクリプト」→「スクリプトをビルド」で型を読み込みます。"));
    }
}

/// @brief 表示中の Transform だけを編集し、Escape は編集中の操作を取り消す
void draw_authoring_transform(const EditorUiContext &a_context, EditorUiState &a_state,
                              std::vector<EditorAction> &a_actions)
{
    // InputText の所有権を変更せず、実 Scalar と同じ Owner として Escape を観測する
    const bool cancelInput = a_state.hasEdit && a_state.activeInputId != 0 &&
                             ImGui::IsKeyPressed(ImGuiKey_Escape, ImGuiInputFlags_None, a_state.activeInputId);
    for (std::size_t index = 0; index < k_transformFields.size(); ++index)
    {
        const auto &field = k_transformFields[index];
        const EditorDisabledScope disabled(!field.property.access.can_edit_saved_value());
        edit_transform_field(a_state, a_actions, a_context, field, static_cast<int>(index), cancelInput);
        if (field.property.kind == PropertyValueKind::Quaternion && a_state.hasInvalidRotationInput)
        {
            ImGui::TextWrapped(a_context.text("Enter finite rotation values. The last valid rotation is kept.",
                                              "有限の回転値を入力してください。直前の有効値を保持しています。"));
        }
    }
    if (cancelInput)
    {
        finish_transform_input(a_state, a_actions, EditorActionKind::CancelTransformEdit);
    }
}

/// @brief Transform を閉じるとき、非表示になる Scalar の編集を確定する
void finish_hidden_transform(EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    const auto inputId = a_state.wasPlaying ? a_state.playTransform.activeInputId : a_state.activeInputId;
    if (inputId && ImGui::GetActiveID() == inputId)
    {
        ImGui::ClearActiveID();
    }
    // Play の値は入力時に送信済み。Authoring の Draft は他の Component の操作より先に確定する
    a_state.playTransform.hasEdit = false;
    a_state.playTransform.activeField = -1;
    a_state.playTransform.activeInputId = 0;
    if (a_state.hasEdit)
    {
        finish_transform_input(a_state, a_actions);
    }
}

/// @brief Game View の基準矩形、Canvas の子配置と実行時の初期値を編集する
void draw_game_ui_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                            EditorUiState &a_state, std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorDisabledScope disabled(!a_canEdit);
    const EditorIdScope objectId(a_object.objectId.c_str());
    auto ui = *a_object.gameUi;
    const auto kinds = game_ui_kind_labels(a_context);
    int kind = static_cast<int>(ui.kind);
    draw_inspector_field_label(a_context.text("Type", "種類"));
    ImGui::SetNextItemWidth(-1.0f);
    bool changed = ImGui::Combo("##GameUiKind", &kind, kinds.data(), static_cast<int>(kinds.size()));
    if (changed)
    {
        ui.kind = static_cast<GameUiElementKind>(kind);
        if (ui.kind == GameUiElementKind::Canvas)
        {
            ui.size = {1.0f, 1.0f};
            ui.offset = {};
        }
        else
        {
            ui.childLayout = GameUiChildLayout::Free;
        }
        if (ui.kind != GameUiElementKind::Image)
        {
            ui.textureAssetId.clear();
        }
    }

    const auto editPair = [&](const char *a_label, const char *a_id, std::array<float, 2> &a_value,
                              float a_minimum, float a_maximum)
    {
        draw_inspector_field_label(a_label);
        ImGui::SetNextItemWidth(-1.0f);
        changed = ImGui::SliderFloat2(a_id, a_value.data(), a_minimum, a_maximum, "%.3f",
                                      ImGuiSliderFlags_AlwaysClamp) || changed;
    };
    editPair(a_context.text("Anchor", "アンカー"), "##UiAnchor", ui.anchor, 0.0f, 1.0f);
    editPair(a_context.text("Offset", "オフセット"), "##UiOffset", ui.offset, -1.0f, 1.0f);
    editPair(a_context.text("Size", "サイズ"), "##UiSize", ui.size, 0.001f, 1.0f);
    if (changed)
    {
        for (std::size_t axis = 0; axis < ui.offset.size(); ++axis)
        {
            const float remaining = 1.0f - ui.size[axis];
            ui.offset[axis] = std::clamp(ui.offset[axis], -ui.anchor[axis] * remaining,
                                         (1.0f - ui.anchor[axis]) * remaining);
        }
    }
    if (ui.kind == GameUiElementKind::Canvas)
    {
        const std::array layouts{a_context.text("Free", "自由"), a_context.text("Horizontal", "横並び"),
                                 a_context.text("Vertical", "縦並び")};
        int layout = static_cast<int>(ui.childLayout);
        draw_inspector_field_label(a_context.text("Layout", "配置"));
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::Combo("##UiLayout", &layout, layouts.data(), static_cast<int>(layouts.size())))
        {
            ui.childLayout = static_cast<GameUiChildLayout>(layout);
            changed = true;
        }
        if (ui.childLayout != GameUiChildLayout::Free)
        {
            draw_inspector_field_label(a_context.text("Spacing", "間隔"));
            ImGui::SetNextItemWidth(-1.0f);
            changed = ImGui::SliderFloat("##UiSpacing", &ui.spacing, 0.0f, 0.95f, "%.3f",
                                         ImGuiSliderFlags_AlwaysClamp) || changed;
        }
    }
    else if (ui.kind == GameUiElementKind::Image)
    {
        auto reference = ScriptPropertyValue{"texture", ScriptPropertyKind::Asset, 0, false, ui.textureAssetId};
        draw_inspector_field_label(a_context.text("Texture", "テクスチャ"));
        if (draw_inspector_reference("##GameUiTexture", a_context.text("None", "なし"), reference,
                                     ScriptAssetKind::Texture, {}, a_context, a_state, a_canEdit))
        {
            ui.textureAssetId = std::move(reference.text);
            changed = true;
        }
    }
    else
    {
        // Bar は文字を描かない。別の種類へ戻した際に復元できるよう保存済みの値は維持する
        if (ui.kind != GameUiElementKind::Bar)
        {
            std::array<char, k_maxGameUiTextBytes + 1> buffer{};
            std::ranges::copy(ui.text, buffer.begin());
            draw_inspector_field_label(a_context.text("Text", "テキスト"));
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::InputText("##GameUiText", buffer.data(), buffer.size(), ImGuiInputTextFlags_EnterReturnsTrue))
            {
                ui.text = buffer.data();
                changed = true;
            }
        }
        if (ui.kind == GameUiElementKind::Checkbox || ui.kind == GameUiElementKind::Slider ||
            ui.kind == GameUiElementKind::Bar)
        {
            draw_inspector_field_label(a_context.text("Initial Value", "初期値"));
            ImGui::SetNextItemWidth(-1.0f);
            if (ui.kind == GameUiElementKind::Checkbox)
            {
                auto checked = ui.initialValue >= 0.5f;
                if (ImGui::Checkbox("##UiDefault", &checked))
                {
                    ui.initialValue = checked ? 1.0f : 0.0f;
                    changed = true;
                }
            }
            else
            {
                changed = ImGui::SliderFloat("##UiDefault", &ui.initialValue, 0.0f, 1.0f, "%.3f",
                                             ImGuiSliderFlags_AlwaysClamp) || changed;
            }
        }
    }
    if (changed && valid_game_ui_element(ui))
    {
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = std::move(ui);
    }
}

/// @brief Collider の使用する寸法と Trigger 設定を表示する。形状変更で別形状の寸法を失わない
void draw_collider_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                             std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorDisabledScope disabled(!a_canEdit);
    const EditorIdScope objectId(a_object.objectId.c_str());
    auto value = *a_object.collider;
    const std::array shapes{a_context.text("Box", "箱"), a_context.text("Sphere", "球"),
                            a_context.text("Capsule", "カプセル"), a_context.text("Mesh", "メッシュ"),
                            a_context.text("Box 2D (XY)", "箱 2D (XY)")};
    draw_inspector_field_label(a_context.text("Shape", "形状"));
    ImGui::SetNextItemWidth(-1.0f);
    bool changed = false;
    if (ImGui::BeginCombo("##ColliderShape", shapes[static_cast<std::size_t>(value.shape)]))
    {
        for (std::size_t index = 0; index < shapes.size(); ++index)
        {
            const auto shape = static_cast<SceneColliderShape>(index);
            const bool canSelect = shape != SceneColliderShape::Mesh ||
                (a_object.mesh && (!a_object.rigidBody || a_object.rigidBody->motion == SceneRigidBodyMotion::Static));
            const EditorDisabledScope shapeDisabled(!canSelect);
            if (ImGui::Selectable(shapes[index], shape == value.shape) && shape != value.shape)
            {
                value.shape = shape;
                if (shape == SceneColliderShape::Mesh)
                {
                    value.isTrigger = false;
                    value.continuousTrigger = false;
                    value.triggerLayers = ~std::uint32_t{0};
                }
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    changed = edit_inspector_vector(a_context.text("Offset", "オフセット"), "##ColliderOffset", value.offset) || changed;
    if (value.shape == SceneColliderShape::Box || value.shape == SceneColliderShape::Box2D)
    {
        changed = edit_inspector_vector(a_context.text("Half Extents", "半サイズ"), "##ColliderHalfExtents",
                                        value.halfExtents) || changed;
    }
    else if (value.shape != SceneColliderShape::Mesh)
    {
        changed = edit_inspector_scalar(a_context.text("Radius", "半径"), "##ColliderRadius", value.radius) || changed;
        if (value.shape == SceneColliderShape::Capsule)
        {
            changed = edit_inspector_scalar(a_context.text("Half Height", "円柱の半高"), "##ColliderHalfHeight",
                                            value.halfHeight) || changed;
        }
    }
    if (value.shape != SceneColliderShape::Mesh)
    {
        draw_inspector_field_label(a_context.text("Is Trigger", "トリガー"));
        changed = ImGui::Checkbox("##ColliderTrigger", &value.isTrigger) || changed;
        if (value.isTrigger)
        {
            draw_inspector_field_label(a_context.text("Detect crossings", "高速通過を検出"));
            changed = ImGui::Checkbox("##ColliderContinuous", &value.continuousTrigger) || changed;
            draw_inspector_field_label(a_context.text("Trigger layer mask", "対象レイヤーマスク"));
            changed = ImGui::InputScalar("##ColliderTriggerLayers", ImGuiDataType_U32, &value.triggerLayers,
                                         nullptr, nullptr, "%08X", ImGuiInputTextFlags_CharsHexadecimal) || changed;
        }
        else
        {
            value.continuousTrigger = false;
            value.triggerLayers = ~std::uint32_t{0};
        }
    }
    int layer = value.layer;
    draw_inspector_field_label(a_context.text("Collision Layer", "衝突レイヤー"));
    if (ImGui::DragInt("##ColliderLayer", &layer, 1.0f, 0, 31, "%d", ImGuiSliderFlags_AlwaysClamp))
    {
        value.layer = static_cast<std::uint8_t>(layer);
        changed = true;
    }
    if (changed)
    {
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = value;
    }
}

/// @brief Body の運動方式を編集し、質量と重力は Dynamic を選択したときに表示する
void draw_rigid_body_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                                std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorDisabledScope disabled(!a_canEdit);
    const EditorIdScope objectId(a_object.objectId.c_str());
    auto value = *a_object.rigidBody;
    int motion = static_cast<int>(value.motion);
    const std::array motions{a_context.text("Static", "静的"), a_context.text("Kinematic", "キネマティック"),
                             a_context.text("Dynamic", "動的")};
    draw_inspector_field_label(a_context.text("Motion", "運動方式"));
    ImGui::SetNextItemWidth(-1.0f);
    bool changed = false;
    {
        const bool hasMeshCollider = a_object.collider && a_object.collider->shape == SceneColliderShape::Mesh;
        const EditorDisabledScope meshMotionDisabled(hasMeshCollider);
        changed = ImGui::Combo("##BodyMotion", &motion, motions.data(), static_cast<int>(motions.size()));
    }
    value.motion = static_cast<SceneRigidBodyMotion>(motion);
    if (value.motion == SceneRigidBodyMotion::Dynamic)
    {
        changed = edit_inspector_scalar(a_context.text("Mass (kg)", "質量 (kg)"), "##BodyMass", value.mass) || changed;
        draw_inspector_field_label(a_context.text("Use Gravity", "重力を使う"));
        changed = ImGui::Checkbox("##BodyGravity", &value.useGravity) || changed;
    }
    if (changed)
    {
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = value;
    }
}

/// @brief 経路を解除すると通常の Camera に戻す。参照先を切り替えるだけなら調整値を引き継ぐ
[[nodiscard]] bool edit_camera_rail(std::optional<SceneCameraRail> &a_rail, const SceneObjectDescriptor &a_object,
                                    const SceneDescriptor &a_scene, const EditorUiContext &a_context,
                                    EditorUiState &a_state, bool a_canEdit)
{
    const auto reference = [&](const char *a_label, const char *a_widget, std::string &a_id, bool a_spline)
    {
        draw_inspector_field_label(a_label);
        ScriptPropertyValue value;
        value.kind = ScriptPropertyKind::Object;
        value.text = a_id;
        if (!draw_inspector_reference(a_widget, a_context.text("None", "なし"), value, ScriptAssetKind::Any,
                                      a_scene.objects, a_context, a_state, a_canEdit, std::nullopt,
                                      {a_object.objectId, a_spline}))
        {
            return false;
        }
        a_id = std::move(value.text);
        return true;
    };
    std::string path = a_rail ? a_rail->splineId : std::string{};
    bool changed = reference(a_context.text("Camera Spline", "カメラ経路"), "##CameraSpline", path, true);
    if (changed)
    {
        if (path.empty())
        {
            a_rail.reset();
            return true;
        }
        if (!a_rail)
        {
            a_rail.emplace();
        }
        a_rail->splineId = std::move(path);
    }
    if (!a_rail)
    {
        return false;
    }
    auto &settings = a_rail->settings;
    changed = edit_inspector_scalar(a_context.text("Start Distance", "開始距離"), "##CameraStartDistance",
                                    settings.startDistance) || changed;
    changed = edit_inspector_scalar(a_context.text("Playback Speed (x)", "再生倍率"), "##CameraPlaybackSpeed",
                                    settings.playbackSpeed) || changed;
    changed = edit_inspector_vector(a_context.text("Local Offset", "ローカルオフセット"), "##CameraOffset",
                                    settings.offset) || changed;
    draw_inspector_field_label(a_context.text("Follow Tangent", "接線に追従"));
    changed = ImGui::Checkbox("##CameraFollowTangent", &settings.followTangent) || changed;
    changed = reference(a_context.text("Look At", "注視対象"), "##CameraLookAt", a_rail->lookAtId, false) || changed;
    changed = edit_inspector_scalar(a_context.text("Roll (deg)", "ロール（度）"), "##CameraRoll",
                                    settings.rollDegrees) || changed;
    return changed;
}

/// @brief 透視投影と経路設定を同じ Camera の編集履歴に渡す
void draw_camera_inspector(const SceneObjectDescriptor &a_object, const SceneDescriptor &a_scene,
                           const EditorUiContext &a_context, EditorUiState &a_state,
                           std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorDisabledScope disabled(!a_canEdit);
    const EditorIdScope objectId(a_object.objectId.c_str());
    auto camera = *a_object.camera;

    // Clip 距離だけを変更するときは、既存の画角を度から逆変換して丸めない
    float degrees = math::radians_to_degrees(camera.verticalFovRadians);
    bool changed = edit_inspector_scalar(a_context.text("Vertical FOV (deg)", "垂直画角（度）"),
                                         "##CameraVerticalFov", degrees);
    if (changed)
    {
        camera.verticalFovRadians = math::degrees_to_radians(degrees);
    }
    changed = edit_inspector_scalar(a_context.text("Near Clip", "近クリップ距離"), "##CameraNearClip",
                                    camera.nearClip) || changed;
    changed = edit_inspector_scalar(a_context.text("Far Clip", "遠クリップ距離"), "##CameraFarClip",
                                    camera.farClip) || changed;
    changed = edit_camera_rail(camera.rail, a_object, a_scene, a_context, a_state, a_canEdit) || changed;
    if (a_canEdit && changed)
    {
        // Scene の共通検証で画角と 0 < Near < Far をまとめて確認し、不正値なら正本と履歴を維持する
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = camera;
    }
}

/// @brief 光源の位置は Transform に任せ、色・強度・到達距離・影の設定を編集する
void draw_point_light_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                                std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorDisabledScope disabled(!a_canEdit);
    const EditorIdScope objectId(a_object.objectId.c_str());
    auto light = *a_object.pointLight;
    bool changed = edit_inspector_vector(a_context.text("Color (RGB)", "色（RGB）"), "##PointColor", light.color);
    changed = edit_inspector_scalar(a_context.text("Intensity", "強度"), "##PointIntensity", light.intensity) || changed;
    changed = edit_inspector_scalar(a_context.text("Range", "範囲"), "##PointRange", light.range) || changed;
    draw_inspector_field_label(a_context.text("Cast Shadows", "影を落とす"));
    changed = ImGui::Checkbox("##PointCastsShadow", &light.castsShadow) || changed;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
    {
        ImGui::SetTooltip("%s", a_context.text("Up to 16 point lights share the shadow atlas.",
                                              "影が有効な点光源から最大16灯でアトラスを分割します。"));
    }
    if (changed)
    {
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = light;
    }
}

/// @brief 向きは Transform の回転に任せ、色・強度・影の設定を Scene の編集履歴へ渡す
void draw_directional_light_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                                      std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorDisabledScope disabled(!a_canEdit);
    const EditorIdScope objectId(a_object.objectId.c_str());
    auto light = *a_object.directionalLight;
    bool changed = edit_inspector_vector(
        a_context.text("Color (RGB)", "色（RGB）"), "##DirectionalColor", light.color);
    changed = edit_inspector_scalar(
        a_context.text("Intensity", "強度"), "##DirectionalIntensity", light.intensity) || changed;
    draw_inspector_field_label(a_context.text("Cast Shadows", "影を落とす"));
    changed = ImGui::Checkbox("##DirectionalCastsShadow", &light.castsShadow) || changed;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
    {
        ImGui::SetTooltip("%s", a_context.text("Up to 16 directional lights share the shadow atlas.",
                                              "影が有効な平行光源から最大16灯でアトラスを分割します。"));
    }
    if (changed)
    {
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = light;
    }
}

/// @brief 光源の姿勢は Transform に任せ、照射範囲・減衰に使う半角・影の設定を編集する
void draw_spot_light_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                               std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorDisabledScope disabled(!a_canEdit);
    const EditorIdScope objectId(a_object.objectId.c_str());
    auto light = *a_object.spotLight;
    bool changed = edit_inspector_vector(a_context.text("Color (RGB)", "色（RGB）"), "##SpotColor", light.color);
    changed = edit_inspector_scalar(a_context.text("Intensity", "強度"), "##SpotIntensity", light.intensity) || changed;
    changed = edit_inspector_scalar(a_context.text("Range", "範囲"), "##SpotRange", light.range) || changed;
    changed = edit_inspector_scalar(a_context.text("Inner Half Angle (°)", "内側半角 (°)"), "##SpotInnerAngle",
                                    light.innerAngleDegrees) || changed;
    changed = edit_inspector_scalar(a_context.text("Outer Half Angle (°)", "外側半角 (°)"), "##SpotOuterAngle",
                                    light.outerAngleDegrees) || changed;
    draw_inspector_field_label(a_context.text("Cast Shadows", "影を落とす"));
    changed = ImGui::Checkbox("##SpotCastsShadow", &light.castsShadow) || changed;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
    {
        ImGui::SetTooltip("%s", a_context.text("Up to 64 spot lights share the shadow atlas.",
                                              "影が有効なスポットライトから最大64灯でアトラスを分割します。"));
    }
    if (changed)
    {
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = light;
    }
}

/// @brief 音源の型を Catalog で絞り、再生条件を Scene の編集履歴へ渡す
void draw_audio_source_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                                 EditorUiState &a_state, std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorIdScope objectId(a_object.objectId.c_str());
    auto audio = *a_object.audioSource;
    ScriptPropertyValue clip{"audio", ScriptPropertyKind::Asset, 0, false, audio.clipAssetId};
    bool changed = false;
    draw_inspector_field_label(a_context.text("Audio Clip", "音声クリップ"));
    {
        const EditorDisabledScope disabled(!a_canEdit || !a_context.canManageAssets);
        changed = draw_inspector_reference("##AudioClip", a_context.text("None", "なし"), clip,
                                           ScriptAssetKind::Audio, {}, a_context, a_state, a_canEdit);
        if (changed)
        {
            audio.clipAssetId = std::move(clip.text);
        }
    }
    const EditorDisabledScope disabled(!a_canEdit);
    draw_inspector_field_label(a_context.text("Volume", "音量"));
    ImGui::SetNextItemWidth(-1);
    changed = ImGui::SliderFloat("##AudioVolume", &audio.volume, 0.0f, 1.0f, "%.2f",
                                 ImGuiSliderFlags_AlwaysClamp) || changed;
    draw_inspector_field_label(a_context.text("Play on Start", "開始時に再生"));
    changed = ImGui::Checkbox("##AudioPlayOnStart", &audio.playOnStart) || changed;
    draw_inspector_field_label(a_context.text("Loop", "ループ"));
    changed = ImGui::Checkbox("##AudioLoop", &audio.isLooping) || changed;
    auto &settings = audio.settings;
    draw_inspector_field_label(a_context.text("Output", "出力先"));
    constexpr std::array buses{"BGM", "SFX"};
    int bus = settings.bus == AudioBus::Bgm ? 0 : 1;
    if (ImGui::Combo("##AudioOutput", &bus, buses.data(), static_cast<int>(buses.size())))
    {
        settings.bus = bus == 0 ? AudioBus::Bgm : AudioBus::Sfx;
        changed = true;
    }
    draw_inspector_field_label(a_context.text("Listener", "リスナー"));
    changed |= ImGui::Checkbox("##AudioListener", &settings.isListener);
    draw_inspector_field_label(a_context.text("Spatialize", "3D 音響"));
    changed |= ImGui::Checkbox("##AudioSpatial", &settings.isSpatial);
    if (settings.isSpatial)
    {
        draw_inspector_field_label(a_context.text("Min distance", "減衰開始距離"));
        changed |= ImGui::DragFloat("##AudioNear", &settings.minDistance, 0.05f, 0.0f, settings.maxDistance,
                                    "%.2f", ImGuiSliderFlags_AlwaysClamp);
        draw_inspector_field_label(a_context.text("Max distance", "最大距離"));
        changed |= ImGui::DragFloat("##AudioFar", &settings.maxDistance, 0.1f, settings.minDistance,
                                    (std::numeric_limits<float>::max)(), "%.2f", ImGuiSliderFlags_AlwaysClamp);
        draw_inspector_field_label(a_context.text("Rolloff", "減衰指数"));
        changed |= ImGui::DragFloat("##AudioRolloff", &settings.rolloff, 0.01f, 0.01f, 16.0f, "%.2f",
                                    ImGuiSliderFlags_AlwaysClamp);
        draw_inspector_field_label(a_context.text("Directivity", "指向性"));
        changed |= ImGui::SliderFloat("##AudioDirection", &settings.directivity, 0.0f, 1.0f, "%.2f",
                                      ImGuiSliderFlags_AlwaysClamp);
    }
    if (!settings.valid())
    {
        ImGui::TextUnformatted(a_context.text("Max distance must exceed min distance", "最大距離を減衰開始距離より大きくしてください"));
        return;
    }
    if (changed)
    {
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = std::move(audio);
    }
}

/// @brief Effect の永続 ID と Object ごとの自動再生を一回の Scene 編集にまとめる
void draw_effect_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                            EditorUiState &a_state, std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    const EditorIdScope objectId(a_object.objectId.c_str());
    const EditorDisabledScope disabled(!a_canEdit);
    auto effect = *a_object.effect;
    draw_inspector_field_label(a_context.text("Effect Asset", "エフェクトアセット"));
    bool changed = draw_effect_reference(a_context, a_state, effect.effectAssetId, a_canEdit && a_context.canManageAssets);
    draw_inspector_field_label(a_context.text("Play on Start", "開始時に再生"));
    changed = ImGui::Checkbox("##EffectPlayOnStart", &effect.playOnStart) || changed;
    if (changed)
    {
        emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
        a_actions.back().componentValues = std::move(effect);
    }
}

/// @brief 選択 Object の Component を縦に並べ、見出しごとに独立して開閉できるようにする
void draw_component_sections(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                             const SceneDocument &a_document, EditorUiState &a_state,
                             std::vector<EditorAction> &a_actions)
{
    const bool canEdit = !a_context.isPlaying && !a_context.isPlayBusy && !a_document.is_transform_editing();
    const auto drawSection = [&](bool a_isPresent, const char *a_label, const auto &a_draw, bool *a_keep,
                                 const auto &a_values)
    {
        if (!a_isPresent)
        {
            return false;
        }
        constexpr bool hasValueMenu = !std::is_same_v<std::decay_t<decltype(a_values)>, std::nullptr_t>;
        const auto flags = ImGuiTreeNodeFlags_DefaultOpen | (hasValueMenu ? ImGuiTreeNodeFlags_AllowOverlap : 0);
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        const bool isOpen = ImGui::CollapsingHeader(a_label, a_keep, flags);
        if (a_keep && !*a_keep)
        {
            return false;
        }
        // 見出しを ID の親にし、常に複数の Component が表示されても入力欄が競合しないようにする
        ImGui::PushOverrideID(ImGui::GetItemID());
        struct SectionIdScope final
        {
            /// @brief 描画中に例外が出ても ID Stack を復元する
            ~SectionIdScope() { ImGui::PopID(); }
        } sectionId;
        if constexpr (hasValueMenu)
        {
            EditorIdScope objectId(a_object.objectId.c_str());
            using Value = std::decay_t<decltype(a_values())>;
            const auto *copied = a_state.componentClipboard
                ? std::get_if<editorComponentValues>(&*a_state.componentClipboard) : nullptr;
            const bool canPaste = copied && std::holds_alternative<Value>(*copied);
            if (canEdit && ImGui::IsItemClicked(ImGuiMouseButton_Right))
            {
                ImGui::OpenPopup("##ComponentValuesMenu");
            }
            const auto &style = ImGui::GetStyle();
            const float width = ImGui::CalcTextSize("...").x + 2 * style.FramePadding.x;
            ImGui::SameLine(right - width - (a_keep ? ImGui::GetFrameHeight() : 0.0f));
            const auto operation = draw_inspector_value_menu(a_context, canEdit, canPaste);
            if (operation == EditorValueOperation::Copy)
            {
                a_state.componentClipboard = editorComponentValues(a_values());
            }
            else if (operation == EditorValueOperation::Reset || operation == EditorValueOperation::Paste)
            {
                emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
                if (operation == EditorValueOperation::Paste)
                {
                    a_actions.back().componentValues = *copied;
                }
                else if constexpr (std::is_same_v<Value, SceneSplineDescriptor>)
                {
                    a_actions.back().componentValues = default_editor_spline();
                }
                else
                {
                    a_actions.back().componentValues = Value{};
                }
            }
        }
        if (isOpen)
        {
            a_draw();
        }
        return isOpen;
    };

    const bool isTransformVisible = drawSection(true,
        a_context.text("Transform###InspectorTransform", "トランスフォーム###InspectorTransform"), [&]
        {
            if (a_context.isPlaying)
            {
                draw_play_transform(a_object, a_context, a_state, a_actions);
            }
            else
            {
                draw_authoring_transform(a_context, a_state, a_actions);
            }
        }, nullptr, [&] { return a_object.transform.value_or(math::floatTransform{}); });
    if (!isTransformVisible)
    {
        finish_hidden_transform(a_state, a_actions);
    }
    const bool canRemove = canEdit;
    const auto remove = [&](EditorComponentKind a_kind)
    {
        emit_editor_action(a_actions, EditorActionKind::RemoveComponent, a_object.objectId);
        a_actions.back().component = a_kind;
    };
    bool keepMesh = true;
    drawSection(a_object.mesh.has_value(), a_context.text("Mesh###InspectorMesh", "メッシュ###InspectorMesh"), [&]
    {
        const auto &id = a_object.mesh->assetId;
        draw_inspector_field_label(a_context.text("Model", "モデル"));
        const bool canEditModel = canEdit && a_context.canManageAssets;
        EditorDisabledScope disabled(!canEditModel);
        EditorIdScope objectId(a_object.objectId.c_str());
        ScriptPropertyValue value{"model", ScriptPropertyKind::Asset, 0, false, id == k_cubeMeshId ? std::string{} : id};
        if (draw_inspector_reference("##Model", a_context.text("Cube", "キューブ"), value,
                                     ScriptAssetKind::Model, {}, a_context, a_state, canEditModel))
        {
            emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
            a_actions.back().componentValues = value.text.empty() ? SceneMeshDescriptor{}
                                                                  : SceneMeshDescriptor{std::move(value.text)};
        }
        else
        {
            draw_animation_inspector(a_document.scene().descriptor(), a_object, a_context, a_state, a_actions);
        }
    }, canRemove ? &keepMesh : nullptr, [&] { return *a_object.mesh; });
    if (!keepMesh)
    {
        remove(EditorComponentKind::Mesh);
    }
    bool keepCamera = true;
    drawSection(a_object.camera.has_value(), a_context.text("Camera###InspectorCamera", "カメラ###InspectorCamera"), [&]
    {
        const auto &scene = a_context.isPlaying && a_context.playScene ? *a_context.playScene
                                                                       : a_document.scene().descriptor();
        draw_camera_inspector(a_object, scene, a_context, a_state, a_actions, canEdit);
    }, canRemove ? &keepCamera : nullptr, [&] { return *a_object.camera; });
    if (!keepCamera)
    {
        remove(EditorComponentKind::Camera);
    }
    bool keepPointLight = true;
    drawSection(a_object.pointLight.has_value(),
        a_context.text("Point Light###InspectorPointLight", "点光源###InspectorPointLight"),
        [&] { draw_point_light_inspector(a_object, a_context, a_actions, canEdit); },
        canRemove ? &keepPointLight : nullptr, [&] { return *a_object.pointLight; });
    if (!keepPointLight)
    {
        remove(EditorComponentKind::PointLight);
    }
    bool keepDirectionalLight = true;
    drawSection(a_object.directionalLight.has_value(),
        a_context.text("Directional Light###InspectorDirectionalLight", "平行光源###InspectorDirectionalLight"),
        [&] { draw_directional_light_inspector(a_object, a_context, a_actions, canEdit); },
        canRemove ? &keepDirectionalLight : nullptr, [&] { return *a_object.directionalLight; });
    if (!keepDirectionalLight)
    {
        remove(EditorComponentKind::DirectionalLight);
    }
    bool keepSpotLight = true;
    drawSection(a_object.spotLight.has_value(),
        a_context.text("Spot Light###InspectorSpotLight", "スポットライト###InspectorSpotLight"),
        [&] { draw_spot_light_inspector(a_object, a_context, a_actions, canEdit); },
        canRemove ? &keepSpotLight : nullptr, [&] { return *a_object.spotLight; });
    if (!keepSpotLight)
    {
        remove(EditorComponentKind::SpotLight);
    }
    bool keepAudioSource = true;
    drawSection(a_object.audioSource.has_value(),
        a_context.text("Audio Source###InspectorAudioSource", "音源###InspectorAudioSource"),
        [&] { draw_audio_source_inspector(a_object, a_context, a_state, a_actions, canEdit); },
        canRemove ? &keepAudioSource : nullptr, [&] { return *a_object.audioSource; });
    if (!keepAudioSource)
    {
        remove(EditorComponentKind::AudioSource);
    }
    bool keepEffect = true;
    drawSection(a_object.effect.has_value(),
        a_context.text("Effect###InspectorEffect", "エフェクト###InspectorEffect"),
        [&] { draw_effect_inspector(a_object, a_context, a_state, a_actions, canEdit); },
        canRemove ? &keepEffect : nullptr, [&] { return *a_object.effect; });
    if (!keepEffect)
    {
        remove(EditorComponentKind::Effect);
    }
    bool keepLine = true;
    drawSection(a_object.line.has_value(),
        a_context.text("Line Renderer###InspectorLine", "ラインレンダラー###InspectorLine"), [&]
    {
        EditorDisabledScope disabled(!canEdit);
        auto line = *a_object.line;
        float start[]{line.start.x, line.start.y, line.start.z};
        float end[]{line.end.x, line.end.y, line.end.z};
        float color[]{line.color.x, line.color.y, line.color.z, line.color.w};
        draw_inspector_field_label(a_context.text("Start", "始点"));
        bool changed = ImGui::DragFloat3("##LineStart", start, 0.05f);
        draw_inspector_field_label(a_context.text("End", "終点"));
        changed = ImGui::DragFloat3("##LineEnd", end, 0.05f) || changed;
        draw_inspector_field_label(a_context.text("Color", "色"));
        changed = ImGui::ColorEdit4("##LineColor", color) || changed;
        if (changed)
        {
            emit_editor_action(a_actions, EditorActionKind::SetComponentValues, a_object.objectId);
            a_actions.back().componentValues = RenderLine{
                {start[0], start[1], start[2]}, {end[0], end[1], end[2]}, {color[0], color[1], color[2], color[3]}};
        }
    }, canRemove ? &keepLine : nullptr, [&] { return *a_object.line; });
    if (!keepLine)
    {
        remove(EditorComponentKind::LineRenderer);
    }
    bool keepSpline = true;
    drawSection(
        a_object.spline.has_value(), a_context.text("Spline###InspectorSpline", "スプライン###InspectorSpline"),
        [&] { draw_spline_inspector(a_object, a_context, a_state, a_actions, canEdit); },
        canRemove ? &keepSpline : nullptr, [&] { return *a_object.spline; });
    if (!keepSpline)
    {
        remove(EditorComponentKind::Spline);
    }
    bool keepNavigation = true;
    drawSection(a_object.navigation.has_value(),
        a_context.text("Navigation###InspectorNavigation", "ナビゲーション###InspectorNavigation"), [&]
    {
        const auto &scene = a_context.isPlaying && a_context.playScene ? *a_context.playScene
                                                                       : a_document.scene().descriptor();
        draw_navigation_inspector(a_object, scene, a_document.revision(), a_context, a_state, a_actions, canEdit);
    }, canRemove ? &keepNavigation : nullptr, [&] { return *a_object.navigation; });
    if (!keepNavigation)
    {
        remove(EditorComponentKind::Navigation);
    }
    bool keepGameUi = true;
    drawSection(a_object.gameUi.has_value(), a_context.text("Game UI###InspectorGameUi", "ゲーム UI###InspectorGameUi"),
        [&] { draw_game_ui_inspector(a_object, a_context, a_state, a_actions, canEdit); },
        canRemove ? &keepGameUi : nullptr, [&] { return *a_object.gameUi; });
    if (!keepGameUi)
    {
        remove(EditorComponentKind::GameUi);
    }
    const auto *model = material_model(a_object, a_context);
    const bool hasSlots = model && !model->materialSlots.empty();
    bool keepMaterial = true;
    drawSection((a_object.mesh || a_object.material) && !hasSlots,
        a_object.mesh ? a_context.text("Material###InspectorMaterial", "マテリアル###InspectorMaterial")
                      : a_context.text("Decal###InspectorDecal", "デカール###InspectorDecal"),
        [&] { draw_material_inspector(a_object, a_context, a_state, a_actions, canEdit && a_context.canManageAssets); },
        canRemove && a_context.canManageAssets && a_object.material ? &keepMaterial : nullptr,
        [&] { return a_object.material.value_or(SceneMaterialDescriptor{}); });
    if (!keepMaterial)
    {
        request_material(a_actions, a_object.objectId, {}, !a_object.mesh);
    }
    drawSection(hasSlots || !a_object.materialSlotOverrides.empty(),
        a_context.text("Material Slots###InspectorMaterialSlots", "マテリアルスロット###InspectorMaterialSlots"),
        [&]
        {
            draw_material_slot_inspector(a_object, model, a_context, a_state, a_actions,
                                         canEdit && a_context.canManageAssets);
        }, nullptr, nullptr);
    bool keepCollider = true;
    drawSection(a_object.collider.has_value(),
        a_context.text("Collider###InspectorCollider", "コライダー###InspectorCollider"),
        [&] { draw_collider_inspector(a_object, a_context, a_actions, canEdit); },
        canRemove ? &keepCollider : nullptr, [&] { return *a_object.collider; });
    if (!keepCollider)
    {
        remove(EditorComponentKind::Collider);
    }
    bool keepRigidBody = true;
    drawSection(keepCollider && a_object.rigidBody.has_value(),
        a_context.text("Rigid Body###InspectorRigidBody", "剛体###InspectorRigidBody"),
        [&] { draw_rigid_body_inspector(a_object, a_context, a_actions, canEdit); },
        canRemove ? &keepRigidBody : nullptr, [&] { return *a_object.rigidBody; });
    if (!keepRigidBody)
    {
        remove(EditorComponentKind::RigidBody);
    }
    drawSection(!a_object.scripts.empty(), a_context.text("Scripts###InspectorScripts", "スクリプト###InspectorScripts"),
        [&]
        {
            const auto &scene = a_context.isPlaying && a_context.playScene ? *a_context.playScene
                                                                          : a_document.scene().descriptor();
            draw_script_inspector(a_object, scene.objects, a_context, a_state, a_actions, canEdit);
        }, nullptr, nullptr);
}
} // namespace

void draw_transform_inspector(const SceneDocument &a_document, const SceneObjectDescriptor *a_object,
                              const EditorUiContext &a_context, EditorUiState &a_state,
                              std::vector<EditorAction> &a_actions)
{
    if (a_state.wasPlaying != a_context.isPlaying)
    {
        // Editor と Play の入力 Scope を分離し、終了時に編集中の値を保存正本へ反映しない
        const auto inputId = a_state.wasPlaying ? a_state.playTransform.activeInputId : a_state.activeInputId;
        if (inputId && ImGui::GetActiveID() == inputId)
        {
            ImGui::ClearActiveID();
        }
        a_state.playTransform = {};
        a_state.hasEdit = false;
        a_state.activeField = -1;
        a_state.activeInputId = 0;
        a_state.needsSync = true;
        a_state.hasInvalidRotationInput = false;
        a_state.wasPlaying = a_context.isPlaying;
    }
    if (!a_context.isPlaying)
    {
        synchronize_input(a_document, a_state, a_object);
    }
    const auto *viewport = ImGui::GetMainViewport();
    const float width = (std::max)(a_context.displayWidth, 1.0f);
    const float height = (std::max)(a_context.displayHeight, 1.0f);
    const float panelWidth = (std::min)(300.0f, width * 0.27f);
    const float top = editor_panel_top();
    set_initial_panel(viewport->WorkPos.x + width - panelWidth, top, panelWidth,
                      (std::max)(height - (top - viewport->Pos.y) - 32 - a_context.reservedBottomHeight, 64.0f));
    PanelScope panel(a_context.text("Inspector##EditorInspector", "インスペクター###Inspector##EditorInspector"),
                     ImGuiWindowFlags_NoCollapse);
    if (!panel.is_visible())
    {
        finish_hidden_transform(a_state, a_actions);
        return;
    }
    if (!a_context.isProjectOpen)
    {
        finish_hidden_transform(a_state, a_actions);
        ImGui::TextUnformatted(a_context.text("No project open", "プロジェクト未選択"));
        return;
    }
    if (!a_object)
    {
        finish_hidden_transform(a_state, a_actions);
        ImGui::TextUnformatted(a_context.text("Select an object.", "オブジェクトを選択してください。"));
        return;
    }
    draw_object_name(a_document, *a_object, a_context, a_state, a_actions);
    draw_prefab_source(a_document, *a_object, a_context, a_state, a_actions);
    draw_component_sections(*a_object, a_context, a_document, a_state, a_actions);
    draw_add_component(*a_object, a_context, a_document.is_transform_editing(), a_actions);
}
} // namespace cue

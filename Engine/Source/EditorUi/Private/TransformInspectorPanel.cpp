#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <variant>

#include <imgui_internal.h>

#include <Scene/TransformMetadata.h>

namespace cue
{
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
    ImGui::TextUnformatted(style.label.data(), style.label.data() + style.label.size());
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
    a_state.hasTransform = a_object && a_object->transform.has_value();
    a_state.needsSync = false;
    if (!a_state.hasTransform)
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
    ImGui::TextDisabled(a_context.text("Play instance only. Changes are not saved.",
                                       "変更は再生中のインスタンスだけに適用され、保存されません。"));
    ImGui::TextDisabled(
        a_context.text("Escape restores the value before this edit.", "Esc キーで編集前の値に戻します。"));
}
/// @brief Scene の Material 参照を表示し、停止中は Project 内の登録済み Material へ変更する
void draw_material_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                             std::vector<EditorAction> &a_actions, bool a_isTransformEditing)
{
    if (!a_object.mesh)
        return;
    const std::string_view id = a_object.material ? std::string_view(a_object.material->assetId) : std::string_view{};
    const auto found = std::ranges::find(a_context.materials, id, &EditorMaterialChoice::assetId);
    const char *defaultLabel = a_context.text("Default", "既定");
    const char *label = id.empty() ? defaultLabel
                         : found != a_context.materials.end() ? found->name.c_str()
                         : a_context.text("Missing Material", "マテリアルが見つかりません");
    const auto *field = a_context.text("Material", "マテリアル###Material");
    if (a_context.isPlaying)
    {
        ImGui::Text("%s: %s", a_context.text("Material", "マテリアル"), label);
        return;
    }
    const EditorDisabledScope disabled(!a_context.canManageAssets || a_isTransformEditing);
    if (!ImGui::BeginCombo(field, label))
        return;
    struct ComboScope final
    {
        /// @brief 操作要求の確保に失敗しても Combo Popup を閉じる
        ~ComboScope() { ImGui::EndCombo(); }
    } combo;
    const auto select = [&](std::string_view a_id)
    {
        EditorAction action;
        action.kind = EditorActionKind::SetMaterial;
        action.objectId = a_object.objectId;
        action.materialAssetId = a_id;
        a_actions.push_back(std::move(action));
    };
    if (ImGui::Selectable(defaultLabel, id.empty()) && !id.empty())
        select({});
    for (const auto &choice : a_context.materials)
    {
        ImGui::PushID(choice.assetId.c_str());
        const bool selected = ImGui::Selectable(choice.name.c_str(), choice.assetId == id);
        ImGui::PopID();
        if (selected && choice.assetId != id)
            select(choice.assetId);
    }
}
} // namespace

Result<void> draw_transform_inspector(const SceneDocument &a_document, const EditorUiContext &a_context,
                                      EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    if (a_state.wasPlaying != a_context.isPlaying)
    {
        // Editor と Play の入力 Scope を分離し、終了時に編集中の値を保存正本へ反映しない
        const auto inputId = a_state.wasPlaying ? a_state.playTransform.activeInputId : a_state.activeInputId;
        if (inputId && ImGui::GetActiveID() == inputId)
            ImGui::ClearActiveID();
        a_state.playTransform = {};
        a_state.hasEdit = false;
        a_state.activeField = -1;
        a_state.activeInputId = 0;
        a_state.needsSync = true;
        a_state.hasInvalidRotationInput = false;
        a_state.wasPlaying = a_context.isPlaying;
    }
    const SceneObjectDescriptor *object = nullptr;
    const auto *descriptor = a_context.isPlaying ? a_context.playScene : &a_document.scene().descriptor();
    if (descriptor)
    {
        for (const auto &candidate : descriptor->objects)
            if (candidate.objectId == a_document.selected_object_id())
            {
                object = &candidate;
                break;
            }
    }
    if (!a_context.isPlaying)
        synchronize_input(a_document, a_state, object);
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
        return Result<void>::success();
    if (!a_context.isProjectOpen)
    {
        ImGui::TextUnformatted(a_context.text("No project open", "プロジェクト未選択"));
        return Result<void>::success();
    }
    if (!object)
    {
        ImGui::TextUnformatted(a_context.text("Select an object.", "オブジェクトを選択してください。"));
        return Result<void>::success();
    }
    draw_object_name(a_document, *object, a_context, a_state, a_actions);
    ImGui::Separator();
    if (a_context.isPlaying)
    {
        draw_play_transform(*object, a_context, a_state, a_actions);
        draw_material_inspector(*object, a_context, a_actions, false);
        draw_script_inspector(*object, a_context, a_actions);
        return Result<void>::success();
    }
    // InputText の所有権を変更せず、実 Scalar と同じ Owner として Escape を観測する
    // 内部 API 依存は入力 Panel に限定する。追従条件は Module の README に記載する
    const bool cancelInput = a_state.hasEdit && a_state.activeInputId != 0 &&
                             ImGui::IsKeyPressed(ImGuiKey_Escape, ImGuiInputFlags_None, a_state.activeInputId);
    if (a_state.hasTransform)
    {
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
        ImGui::Spacing();
        ImGui::TextDisabled(a_context.text("Drag to edit. Double-click for a value.",
                                           "ドラッグで調整し、ダブルクリックで値を入力できます。"));
        ImGui::TextDisabled(
            a_context.text("Escape cancels the current edit.", "Esc キーで編集中の変更を取り消します。"));
    }
    if (object->mesh)
    {
        ImGui::Separator();
        ImGui::TextUnformatted(a_context.text("Mesh: Cube", "メッシュ（キューブ）"));
        draw_material_inspector(*object, a_context, a_actions, a_document.is_transform_editing());
    }
    if (object->camera)
    {
        ImGui::Separator();
        ImGui::TextUnformatted(a_context.text("Perspective Camera", "透視投影カメラ"));
    }
    if (cancelInput)
        finish_transform_input(a_state, a_actions, EditorActionKind::CancelTransformEdit);
    draw_script_inspector(*object, a_context, a_actions);
    return Result<void>::success();
}
} // namespace cue

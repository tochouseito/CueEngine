#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <utility>

#include <Foundation/BuiltinAssetId.h>
#include <Scene/SceneObjectKey.h>

namespace cue
{
namespace
{
/// @brief 操作要求の所有文字列の確保失敗でも Combo の Popup を閉じる
class ScriptComboScope final
{
  public:
    /// @brief BeginCombo の成功後だけ構築する
    ScriptComboScope() = default;
    /// @brief Combo と Popup の Stack を対応させる
    ~ScriptComboScope()
    {
        ImGui::EndCombo();
    }
};

/// @brief 破棄せず保持した保存値を、適用できない理由と一緒に表示する
void draw_property_migration(ScriptPropertyCompatibility a_compatibility, const EditorUiContext &a_context)
{
    switch (a_compatibility)
    {
    case ScriptPropertyCompatibility::Missing:
        ImGui::TextWrapped("%s", a_context.text("This property was removed from the script.",
                                               "この項目は現在のスクリプト定義から削除されています。"));
        break;
    case ScriptPropertyCompatibility::KindChanged:
        ImGui::TextWrapped("%s", a_context.text("The type of this property changed.",
                                               "この項目の型が変更されています。"));
        break;
    case ScriptPropertyCompatibility::NoLongerPersistent:
        ImGui::TextWrapped("%s", a_context.text("This property is no longer saved.",
                                               "この項目は現在の定義では保存対象外です。"));
        break;
    case ScriptPropertyCompatibility::Compatible:
        break;
    }
}

/// @brief 移行対象の ID・保存型・値を確認できる表示へ変換する
std::string migration_value(const ScriptPropertyValue &a_value)
{
    std::string label = a_value.propertyId + " (" + std::string(script_property_format(a_value.kind).tag) + ") ";
    char text[64]{};
    if (a_value.kind == ScriptPropertyKind::Number)
    {
        std::snprintf(text, sizeof(text), "%.17g", a_value.number);
        return label + text;
    }
    if (a_value.kind == ScriptPropertyKind::Boolean)
        return label + (a_value.boolean ? "true" : "false");
    for (std::size_t index = 0; index < script_vector_size(a_value.kind); ++index)
    {
        std::snprintf(text, sizeof(text), "%s%.9g", index ? ", " : "", a_value.vector[index]);
        label += text;
    }
    return label + a_value.text;
}

/// @brief 再割当で Instance を作り直さず、明示確認後にだけ元の設定を置き換える
void draw_migration_preview(const ScriptDescriptor &a_script, const ScriptTypeDescriptor &a_type,
                            const std::string &a_objectId, const EditorUiContext &a_context,
                            std::vector<EditorAction> &a_actions)
{
    if (!ImGui::CollapsingHeader(a_context.text("Preview migration###Migration", "移行内容を確認###Migration")))
        return;
    auto preview = preview_script_migration(a_script, a_type);
    if (!preview.has_value() || preview.try_value()->changes.empty())
        return;
    auto &plan = *preview.try_value();
    for (const auto &change : plan.changes)
    {
        const auto before = std::ranges::find(a_script.properties, change.savedId, &ScriptPropertyValue::propertyId);
        const auto &values = plan.candidate.properties;
        const auto after = std::ranges::find(values, change.currentId, &ScriptPropertyValue::propertyId);
        const auto *reason = change.keepsValue       ? a_context.text("Rename", "改名して引き継ぐ")
                             : after == values.end() ? a_context.text("Remove", "削除")
                                                     : a_context.text("Use default", "既定値に戻す");
        ImGui::TextWrapped("%s  %s", reason, migration_value(*before).c_str());
        if (after != values.end())
            ImGui::TextWrapped("  → %s", migration_value(*after).c_str());
    }
    if (ImGui::Button(a_context.text("Apply migration###ApplyMigration", "移行を適用###ApplyMigration")))
    {
        EditorAction action;
        action.kind = EditorActionKind::MigrateScript;
        action.objectId = a_objectId;
        action.scriptTypeId = a_script.typeId;
        action.scriptInstanceId = a_script.instanceId;
        action.scriptValues = std::move(plan.candidate.properties);
        a_actions.push_back(std::move(action));
    }
}

/// @brief Enum の表示名と保存 ID の対応を使い、宣言された選択肢だけを編集する
bool draw_enum_choices(ScriptPropertyValue &a_value, const ScriptPropertyDescriptor *a_metadata)
{
    const auto options = a_metadata ? std::span<const ScriptPropertyOption>(a_metadata->options)
                                    : std::span<const ScriptPropertyOption>{};
    const auto found = std::ranges::find(options, a_value.text, &ScriptPropertyOption::id);
    const auto *label = found == options.end() ? a_value.text.c_str() : found->displayName.c_str();
    if (!ImGui::BeginCombo("##Value", label))
    {
        return false;
    }
    ScriptComboScope combo;
    return std::ranges::any_of(options, [&](const ScriptPropertyOption &a_option)
    {
        EditorIdScope id(a_option.id.c_str());
        if (ImGui::Selectable(a_option.displayName.c_str(), a_value.text == a_option.id) && a_value.text != a_option.id)
        {
            a_value.text = a_option.id;
            return true;
        }
        return false;
    });
}

/// @brief 保存形式に合わせ、入力が確定した項目だけを編集候補として返す
bool draw_property_value(ScriptPropertyValue &a_value, const ScriptPropertyDescriptor *a_metadata,
                         std::span<const SceneObjectDescriptor> a_objects, const EditorUiContext &a_context,
                         EditorUiState &a_state, bool a_canEdit)
{
    ImGui::SetNextItemWidth(-1);
    constexpr auto k_confirm = ImGuiInputTextFlags_EnterReturnsTrue;
    switch (script_property_format(a_value.kind).valueKind)
    {
    case PropertyValueKind::Number:
        if (a_metadata && a_metadata->range.isInteger && a_metadata->range.contains(a_value.number))
        {
            auto value = static_cast<ImS64>(a_value.number);
            if (!ImGui::InputScalar("##Value", ImGuiDataType_S64, &value, nullptr, nullptr, "%lld", k_confirm))
                return false;
            a_value.number = static_cast<double>(value);
            return true;
        }
        return ImGui::InputDouble("##Value", &a_value.number, 0, 0, "%.3f", k_confirm);
    case PropertyValueKind::Boolean:
        return ImGui::Checkbox("##Value", &a_value.boolean);
    case PropertyValueKind::String:
    {
        std::array<char, k_maxScriptPropertyTextBytes + 1> buffer{};
        std::copy_n(a_value.text.data(), (std::min)(a_value.text.size(), buffer.size() - 1), buffer.data());
        if (ImGui::InputText("##Value", buffer.data(), buffer.size(), k_confirm))
        {
            a_value.text = buffer.data();
            return true;
        }
        return false;
    }
    case PropertyValueKind::Vector2:
    case PropertyValueKind::Vector3:
    case PropertyValueKind::Vector4:
        return ImGui::InputScalarN("##Value", ImGuiDataType_Float, a_value.vector.data(),
                                  static_cast<int>(script_vector_size(a_value.kind)), nullptr, nullptr, "%.3f", k_confirm);
    case PropertyValueKind::Enum:
        return draw_enum_choices(a_value, a_metadata);
    case PropertyValueKind::Reference:
        return draw_inspector_reference("##Value", a_context.text("None", "なし"), a_value,
            a_metadata ? a_metadata->assetKind : ScriptAssetKind::Any, a_objects, a_context, a_state, a_canEdit);
    case PropertyValueKind::Invalid:
    case PropertyValueKind::Quaternion:
        // Script ABI が未対応の種類は編集操作を生成しない
        return false;
    }
    return false;
}
} // namespace

bool draw_inspector_reference(const char *a_widget, const char *a_empty, ScriptPropertyValue &a_value,
                             ScriptAssetKind a_kind, std::span<const SceneObjectDescriptor> a_objects,
                             const EditorUiContext &a_context, EditorUiState &a_state, bool a_canEdit,
                             std::optional<TextureColorSpace> a_textureColorSpace, InspectorObjectFilter a_filter)
{
    const auto matches = [&](const EditorScriptReferenceChoice &a_choice)
    {
        if (!a_choice.matches(a_value.kind, a_kind))
        {
            return false;
        }
        if (a_choice.assetKind != ScriptAssetKind::Texture)
        {
            return !a_textureColorSpace;
        }

        // Texture2D の検索一覧と Drop から Cubemap を外し、色空間指定も同じ候補へ適用する
        const auto texture = std::ranges::lower_bound(a_context.textures, a_choice.id, {}, &TextureAsset::assetId);
        return texture != a_context.textures.end() && texture->assetId == a_choice.id &&
               !texture->isCube && (!a_textureColorSpace || texture->colorSpace == *a_textureColorSpace);
    };
    const auto target = script_property_format(a_value.kind).reference;
    const bool isObject = target == PropertyReferenceKind::Object;
    // Script の ObjectRef は受信者の Scene 内の UUID。別 Scene の同じ UUID へ誤って解決しない
    const auto selected = a_context.isPlaying && a_context.playSelection
                            ? parse_scene_object_key(*a_context.playSelection) : std::nullopt;
    const auto localId = [&](std::string_view a_id) -> std::string_view
    {
        if (!isObject || !a_context.isPlaying)
        {
            return a_id;
        }
        const auto key = parse_scene_object_key(a_id);
        return key && key->ticket == (selected ? selected->ticket : 0) ? key->objectId : std::string_view{};
    };
    const auto matchesObject = [&](const SceneObjectDescriptor &a_object)
    {
        return a_object.objectId != a_filter.excludedId && (!a_filter.requiresSpline || a_object.spline.has_value());
    };
    const char *label = a_value.text.empty() ? a_empty : nullptr;
    if (isObject && !a_value.text.empty())
    {
        const auto found = std::ranges::find_if(a_objects, [&](const auto &a_object)
        { return matchesObject(a_object) && localId(a_object.objectId) == a_value.text; });
        if (found != a_objects.end())
        {
            label = found->name.c_str();
        }
    }
    else if (!isObject)
    {
        const auto found = std::ranges::find_if(a_context.scriptReferences, [&](const auto &a_choice)
        {
            return matches(a_choice) && a_choice.id == a_value.text;
        });
        if (found != a_context.scriptReferences.end())
        {
            label = found->name.c_str();
        }
    }
    // 保存された ID は消さず、未設定・組み込み Mesh と参照切れを区別して再割当を可能にする
    const bool isBuiltin = target == PropertyReferenceKind::Asset && is_builtin_mesh_id(a_value.text) &&
                           (a_kind == ScriptAssetKind::Any || a_kind == ScriptAssetKind::Model);
    std::string missing;
    if (!label)
    {
        if (isBuiltin)
        {
            label = a_value.text.c_str();
        }
        else
        {
            missing = a_context.text("Missing reference: ", "参照先なし: ") + a_value.text;
            label = missing.c_str();
        }
    }
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo(a_widget, label))
    {
        ScriptComboScope combo;
        if (ImGui::IsWindowAppearing())
        {
            a_state.referenceSearch.fill(0);
        }
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##ReferenceSearch", a_context.text("Search by name", "名前で検索"),
                                a_state.referenceSearch.data(), a_state.referenceSearch.size());
        if (ImGui::Selectable(a_empty, a_value.text.empty()) && !a_value.text.empty())
        {
            a_value.text.clear();
            return true;
        }
        const std::string_view query(a_state.referenceSearch.data());
        const auto select = [&](const std::string &a_id, const std::string &a_name)
        {
            const auto value = localId(a_id);
            if (value.empty() || !matches_editor_name(a_name, query))
            {
                return false;
            }
            EditorIdScope id(a_id.c_str());
            if (ImGui::Selectable(a_name.c_str(), a_value.text == value) && a_value.text != value)
            {
                a_value.text = value;
                return true;
            }
            return false;
        };
        if (isObject)
        {
            return std::ranges::any_of(a_objects, [&](const SceneObjectDescriptor &a_object)
            { return matchesObject(a_object) && select(a_object.objectId, a_object.name); });
        }
        return std::ranges::any_of(a_context.scriptReferences, [&](const EditorScriptReferenceChoice &a_choice)
        { return matches(a_choice) && select(a_choice.id, a_choice.name); });
    }

    // Drop の前に現 Scene / Catalog の候補を引き直し、型違いには受入表示も出さない
    const auto *drag = ImGui::GetDragDropPayload();
    if (!a_canEdit || (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) || !drag || drag->DataSize <= 0 ||
        !drag->IsDataType(isObject ? k_hierarchyDragType : k_assetReferenceDragType))
    {
        return false;
    }
    const std::string_view payload(static_cast<const char *>(drag->Data), static_cast<std::size_t>(drag->DataSize));
    const std::string *id = nullptr;
    if (isObject)
    {
        const auto found = std::ranges::find(a_objects, payload, &SceneObjectDescriptor::objectId);
        if (found != a_objects.end() && matchesObject(*found) && !localId(found->objectId).empty())
        {
            id = &found->objectId;
        }
    }
    else
    {
        const auto found = std::ranges::find_if(a_context.scriptReferences, [&](const auto &a_choice)
        { return matches(a_choice) && a_choice.path.utf8() == payload; });
        if (found != a_context.scriptReferences.end())
        {
            id = &found->id;
        }
    }
    if (id && ImGui::BeginDragDropTarget())
    {
        const auto *accepted = ImGui::AcceptDragDropPayload(isObject ? k_hierarchyDragType : k_assetReferenceDragType);
        // Delivery 後に ImGui が Payload を破棄するため、End の前に結果だけを取り出す
        const bool delivered = accepted && accepted->IsDelivery();
        ImGui::EndDragDropTarget();
        if (delivered && a_value.text != localId(*id))
        {
            a_value.text = localId(*id);
            return true;
        }
    }
    return false;
}

void draw_script_type_choices(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                             std::vector<EditorAction> &a_actions)
{
    for (const auto &type : a_context.scriptTypes)
    {
        EditorIdScope typeId(type.typeId.c_str());
        if (ImGui::Selectable(type.displayName.c_str()))
        {
            EditorAction action;
            action.kind = EditorActionKind::AddScript;
            action.objectId = a_object.objectId;
            action.scriptTypeId = type.typeId;
            a_actions.push_back(std::move(action));
        }
    }
    for (const auto &source : a_context.scriptSources)
    {
        if (source.isMissing || std::ranges::find(a_context.scriptTypes, source.scriptTypeId,
                                                 &ScriptTypeDescriptor::typeId) != a_context.scriptTypes.end())
            continue;
        EditorIdScope typeId(source.scriptTypeId.c_str());
        const auto label = source.name + a_context.text(" (build required)", "（ビルド待ち）");
        if (ImGui::Selectable(label.c_str()))
        {
            EditorAction action;
            action.kind = EditorActionKind::AddScript;
            action.objectId = a_object.objectId;
            action.scriptTypeId = source.scriptTypeId;
            a_actions.push_back(std::move(action));
        }
    }
}

EditorValueOperation draw_inspector_value_menu(const EditorUiContext &a_context, bool a_canEdit, bool a_canPaste)
{
    {
        EditorDisabledScope disabled(!a_canEdit);
        if (ImGui::SmallButton("...##ComponentValues"))
        {
            ImGui::OpenPopup("##ComponentValuesMenu");
        }
    }
    if (!ImGui::BeginPopup("##ComponentValuesMenu"))
    {
        return EditorValueOperation::None;
    }
    EditorPopupScope popup;
    if (ImGui::MenuItem(a_context.text("Reset Values", "値をリセット###Reset Values"), nullptr, false, a_canEdit))
    {
        return EditorValueOperation::Reset;
    }
    if (ImGui::MenuItem(a_context.text("Copy Values", "値をコピー###Copy Values"), nullptr, false, a_canEdit))
    {
        return EditorValueOperation::Copy;
    }
    if (ImGui::MenuItem(a_context.text("Paste Values", "値を貼り付け###Paste Values"), nullptr, false,
                        a_canEdit && a_canPaste))
    {
        return EditorValueOperation::Paste;
    }
    return EditorValueOperation::None;
}

void draw_script_inspector(const SceneObjectDescriptor &a_object, std::span<const SceneObjectDescriptor> a_objects,
                           const EditorUiContext &a_context, EditorUiState &a_state,
                           std::vector<EditorAction> &a_actions, bool a_canEditValues)
{
    // 子の終了・再起動で未確定の入力 Buffer を編集正本や別 Session へ持ち越さない
    EditorIdScope objectId(a_object.objectId.c_str());
    EditorIdScope modeId(a_context.isPlaying ? "PlayScripts" : "AuthoringScripts");
    const auto sessionId = std::to_string(a_context.isPlaying ? a_context.playSessionId : 0);
    EditorIdScope sessionScope(sessionId.c_str());
    const SceneObjectDescriptor *object = &a_object;
    if (a_context.isPlaying && a_context.playScene)
    {
        for (const auto &candidate : a_context.playScene->objects)
            if (candidate.objectId == a_object.objectId)
            {
                object = &candidate;
                break;
            }
    }
    if (a_context.isPlaying)
    {
        ImGui::TextWrapped(a_context.text("Changes affect this Play session only. Values update after confirmation.",
                                          "変更はこの再生中だけ有効です。適用が確認されると値が更新されます。"));
    }
    const bool hasMultipleScripts = object->scripts.size() > 1;
    for (std::size_t scriptIndex = 0; scriptIndex < object->scripts.size(); ++scriptIndex)
    {
        const auto &script = object->scripts[scriptIndex];
        EditorIdScope scriptId(script.instanceId.c_str());
        const auto found = std::find_if(a_context.scriptTypes.begin(), a_context.scriptTypes.end(),
                                        [&](const auto &a_type) { return a_type.typeId == script.typeId; });
        const auto *type = found == a_context.scriptTypes.end() ? nullptr : &*found;
        // Play と同じ宣言順・既定値で描画し、移行できない場合は保存値を読み取り専用で残す
        const auto resolved = resolve_script_descriptor(script, type, ScriptPropertyScope::All);
        const bool isCompatible = resolved.has_value();
        const char *name = type ? type->displayName.c_str() : script.typeId.c_str();
        const char *remove = a_context.text("Remove", "削除###Remove");
        const char *moveUp = a_context.text("Up###MoveScriptUp", "上へ###MoveScriptUp");
        const char *moveDown = a_context.text("Down###MoveScriptDown", "下へ###MoveScriptDown");
        const auto &style = ImGui::GetStyle();
        const float buttonPadding = 2 * style.FramePadding.x + style.ItemSpacing.x;
        float actionsWidth = ImGui::CalcTextSize(remove, nullptr, true).x + ImGui::CalcTextSize("...").x +
                             2 * buttonPadding;
        if (hasMultipleScripts)
        {
            actionsWidth += ImGui::CalcTextSize(moveUp, nullptr, true).x +
                            ImGui::CalcTextSize(moveDown, nullptr, true).x + 2 * buttonPadding;
        }
        if (ImGui::CalcTextSize(name).x + actionsWidth > ImGui::GetContentRegionAvail().x)
        {
            draw_inspector_field_label(name);
        }
        else
        {
            ImGui::TextUnformatted(name);
            ImGui::SameLine();
        }
        {
            const auto *copied = a_state.componentClipboard
                ? std::get_if<EditorScriptValues>(&*a_state.componentClipboard) : nullptr;
            const bool canEditValues = a_canEditValues && isCompatible;
            const bool canPaste = copied && copied->typeId == script.typeId && !copied->properties.empty();
            const auto operation = draw_inspector_value_menu(a_context, canEditValues, canPaste);
            if (operation == EditorValueOperation::Copy)
            {
                auto values = resolve_script_descriptor(script, type, ScriptPropertyScope::Editable);
                if (values.has_value())
                {
                    a_state.componentClipboard = EditorScriptValues{script.typeId, std::move(values.try_value()->properties)};
                }
            }
            else if (operation == EditorValueOperation::Reset || operation == EditorValueOperation::Paste)
            {
                EditorAction action;
                action.kind = operation == EditorValueOperation::Reset ? EditorActionKind::ResetScriptValues
                                                                       : EditorActionKind::PasteScriptValues;
                action.objectId = object->objectId;
                action.scriptInstanceId = script.instanceId;
                action.scriptTypeId = script.typeId;
                if (operation == EditorValueOperation::Paste)
                {
                    action.scriptValues = copied->properties;
                }
                a_actions.push_back(std::move(action));
            }
            ImGui::SameLine();
            EditorDisabledScope disabled(a_context.isPlaying || a_context.isPlayBusy);
            if (ImGui::SmallButton(remove))
            {
                EditorAction action;
                action.kind = EditorActionKind::RemoveScript;
                action.objectId = object->objectId;
                action.scriptInstanceId = script.instanceId;
                a_actions.push_back(std::move(action));
            }
            if (hasMultipleScripts)
            {
                // 配列の添字ではなく Instance ID で移動対象を伝える
                const auto draw_move = [&](const char *a_label, EditorActionKind a_kind, bool a_isAtBoundary)
                {
                    ImGui::SameLine();
                    EditorDisabledScope atBoundary(a_isAtBoundary);
                    if (ImGui::SmallButton(a_label))
                    {
                        EditorAction action;
                        action.kind = a_kind;
                        action.objectId = object->objectId;
                        action.scriptInstanceId = script.instanceId;
                        a_actions.push_back(std::move(action));
                    }
                };
                draw_move(moveUp, EditorActionKind::MoveScriptUp, scriptIndex == 0);
                draw_move(moveDown, EditorActionKind::MoveScriptDown, scriptIndex + 1 == object->scripts.size());
            }
        }
        {
            EditorDisabledScope disabled(!a_context.script.canEditSource);
            if (ImGui::SmallButton(a_context.text("Edit Source", "ソースを開く###Edit Source")))
            {
                EditorAction action;
                action.kind = EditorActionKind::OpenScriptSource;
                action.scriptTypeId = script.typeId;
                a_actions.push_back(std::move(action));
            }
        }
        {
            EditorDisabledScope disabled(a_context.isPlaying);
            draw_inspector_field_label(a_context.text("Enabled", "有効"));
            const bool isLabelClicked = ImGui::IsItemClicked();
            bool isEnabled = script.isEnabled;
            const bool changed = ImGui::Checkbox("##Enabled", &isEnabled);
            if (changed || isLabelClicked)
            {
                EditorAction action;
                action.kind = EditorActionKind::SetScriptEnabled;
                action.objectId = object->objectId;
                action.scriptInstanceId = script.instanceId;
                action.isEnabled = isLabelClicked ? !script.isEnabled : isEnabled;
                a_actions.push_back(std::move(action));
            }
        }
        const bool pending = !type && std::ranges::find(a_context.scriptSources, script.typeId,
                                                        &EditorAsset::scriptTypeId) != a_context.scriptSources.end();
        if (pending)
        {
            ImGui::TextWrapped("%s", a_context.text("Attached. Build Scripts to edit properties.",
                                                    "割り当て済みです。ビルド後に項目を編集できます。"));
        }
        else if (!type)
        {
            ImGui::TextWrapped("%s", a_context.text("Script type unavailable. Saved settings are preserved.",
                                                    "スクリプト型を読み込めません。保存済みの設定は保持されます。"));
        }
        else if (script.schemaVersion > type->schemaVersion)
        {
            ImGui::TextWrapped("%s", a_context.text("Saved settings use a newer script definition.",
                                                   "保存済みの設定には、現在より新しいスクリプト定義が必要です。"));
        }
        else if (!isCompatible)
        {
            ImGui::TextWrapped("%s", a_context.text("Saved settings require migration. The original values are preserved.",
                                                   "設定の移行が必要です。元の保存値は保持されます。"));
            if (a_canEditValues && !a_context.isPlaying && !a_context.isPlayBusy)
                draw_migration_preview(script, *type, object->objectId, a_context, a_actions);
        }
        if (!isCompatible && !pending)
        {
            ImGui::TextWrapped("%s", resolved.try_error()->operation.c_str());
        }
        const auto &properties = isCompatible ? resolved.try_value()->properties : script.properties;
        // 未解決型の設定は破壊せず、登録型と一致する Property だけを編集する
        for (std::size_t index = 0; index < properties.size(); ++index)
        {
            const auto &property = properties[index];
            const auto *metadata = type ? type->find_property(property.propertyId) : nullptr;
            if (metadata && metadata->presentation.isHidden)
                continue;
            EditorIdScope propertyId(property.propertyId.c_str());
            if (metadata && !metadata->presentation.heading.empty() && metadata->presentation.elementIndex == 0)
                ImGui::SeparatorText(metadata->presentation.heading.c_str());
            draw_inspector_field_label(metadata ? metadata->displayName : property.propertyId);
            if (metadata && !metadata->presentation.description.empty())
                ImGui::TextWrapped("%s", metadata->presentation.description.c_str());
            if (metadata && metadata->kind == ScriptPropertyKind::Number)
            {
                const auto &range = metadata->range;
                constexpr ScriptPropertyRange k_floatRange{(std::numeric_limits<float>::lowest)(),
                                                           (std::numeric_limits<float>::max)()};
                if (range.isInteger)
                    ImGui::TextDisabled("%s [%.0f, %.0f]", a_context.text("Integer", "整数"), std::ceil(range.minimum),
                                        std::floor(range.maximum));
                else if (range != ScriptPropertyRange{} && range != k_floatRange)
                    ImGui::TextDisabled("%s [%.8g, %.8g]", a_context.text("Range", "範囲"), range.minimum,
                                        range.maximum);
            }
            auto value = property;
            bool changed = false;
            {
                const bool canEdit = isCompatible && metadata && metadata->can_edit() && !a_context.isPlayBusy &&
                                     (a_context.isPlaying || a_canEditValues);
                EditorDisabledScope disabled(!canEdit);
                changed = draw_property_value(value, metadata, a_objects, a_context, a_state, canEdit);
            }
            // 新しい Schema の未知 ID は追加された項目の可能性があるため、削除とは判定しない
            if (!isCompatible && type && script.schemaVersion <= type->schemaVersion)
            {
                const bool isAlias =
                    !metadata &&
                    std::ranges::any_of(type->properties, [&](const auto &a_field)
                                        { return a_field.presentation.previousId == property.propertyId; });
                if (!isAlias)
                    draw_property_migration(check_saved_script_property(metadata, property.kind), a_context);
            }
            if (changed && is_valid_script_property_value(value))
            {
                EditorAction action;
                action.kind = EditorActionKind::SetScriptProperty;
                action.objectId = object->objectId;
                action.scriptInstanceId = script.instanceId;
                action.property = std::move(value);
                a_actions.push_back(std::move(action));
            }
        }
        ImGui::Spacing();
    }
    {
        EditorDisabledScope disabled(a_context.isPlaying || a_context.isPlayBusy ||
                                     object->scripts.size() >= k_maxScriptsPerObject);
        draw_inspector_field_label(a_context.text("Add Script", "スクリプトを追加"));
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##AddScript", a_context.text("Select type...", "型を選択...")))
        {
            ScriptComboScope combo;
            draw_script_type_choices(*object, a_context, a_actions);
        }
    }
    if (a_context.scriptTypes.empty() && a_context.scriptSources.empty())
        ImGui::TextWrapped(a_context.text(
            "No script types loaded. Use Script > Reload Script Types.",
            "スクリプト型がありません。「スクリプト」→「スクリプト型を再読み込み」を実行してください。"));
}
} // namespace cue

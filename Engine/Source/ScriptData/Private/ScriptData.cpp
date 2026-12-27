#include <ScriptData/ScriptData.h>

#include <algorithm>
#include <cmath>
#include <new>
#include <utility>

#include <Foundation/BuiltinAssetId.h>
#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>

namespace cue
{
namespace
{
/// @brief 表示文字列の容量と制御文字を検証し、通信 / File 境界で同じ規則を使う
bool valid_label(std::string_view a_value) noexcept
{
    return !a_value.empty() && a_value.size() <= k_maxScriptPropertyTextBytes && is_valid_utf8_text(a_value) &&
           std::none_of(a_value.begin(), a_value.end(),
                        [](unsigned char a_char) { return a_char < 0x20 || a_char == 0x7f; });
}
/// @brief 外部入力の Schema 失敗を同じ分類へ揃える
Result<void> invalid(const char *a_operation)
{
    return Result<void>::failure({ErrorCategory::InvalidArgument, a_operation});
}
} // namespace

bool is_valid_script_id(std::string_view a_id, bool a_isType) noexcept
{
    return !a_id.empty() && a_id.size() <= 128 &&
           std::all_of(a_id.begin(), a_id.end(),
                       [a_isType](unsigned char a_char)
                       {
                           return (a_char >= 'a' && a_char <= 'z') || (a_char >= 'A' && a_char <= 'Z') ||
                                  (a_char >= '0' && a_char <= '9') || a_char == '_' || a_char == '-' ||
                                  (a_isType && a_char == '.');
                       });
}

bool is_valid_script_property_value(const ScriptPropertyValue &a_value) noexcept
{
    if (!is_valid_script_id(a_value.propertyId) || !std::isfinite(a_value.number))
    {
        return false;
    }
    switch (a_value.kind)
    {
    case ScriptPropertyKind::Number:
    case ScriptPropertyKind::Boolean:
        return true;
    case ScriptPropertyKind::String:
        return a_value.text.empty() || valid_label(a_value.text);
    case ScriptPropertyKind::Enum:
        return is_valid_script_id(a_value.text);
    case ScriptPropertyKind::Vector2:
    case ScriptPropertyKind::Vector3:
    case ScriptPropertyKind::Vector4:
    {
        const auto count = script_vector_size(a_value.kind);
        const auto end = a_value.vector.begin() + static_cast<std::ptrdiff_t>(count);
        return std::all_of(a_value.vector.begin(), end, [](float a_axis) { return std::isfinite(a_axis); }) &&
               std::all_of(end, a_value.vector.end(), [](float a_axis) { return a_axis == 0; });
    }
    case ScriptPropertyKind::Scene:
    case ScriptPropertyKind::Prefab:
    case ScriptPropertyKind::Object:
        return a_value.text.empty() || is_valid_uuid_text(a_value.text);
    case ScriptPropertyKind::Asset:
        return a_value.text.empty() || is_valid_uuid_text(a_value.text) || is_builtin_mesh_id(a_value.text);
    }
    return false;
}

bool script_property_accepts(const ScriptPropertyDescriptor &a_property, const ScriptPropertyValue &a_value) noexcept
{
    return a_property.propertyId == a_value.propertyId && a_property.kind == a_value.kind &&
           is_valid_script_property_value(a_value) &&
           (a_value.kind != ScriptPropertyKind::Asset || a_property.assetKind == ScriptAssetKind::Any ||
            a_property.assetKind == ScriptAssetKind::Model || !is_builtin_mesh_id(a_value.text)) &&
           (a_value.kind != ScriptPropertyKind::Enum ||
            std::ranges::any_of(a_property.options, [&](const auto &a_option) { return a_option.id == a_value.text; }));
}

Result<void> validate_script(const ScriptDescriptor &a_script)
{
    if (!is_valid_uuid_text(a_script.instanceId) || !is_valid_script_id(a_script.typeId, true) ||
        a_script.schemaVersion == 0 || a_script.properties.size() > k_maxScriptProperties)
        return invalid("Script.descriptor");
    for (std::size_t index = 0; index < a_script.properties.size(); ++index)
    {
        const auto &property = a_script.properties[index];
        if (!is_valid_script_property_value(property))
            return invalid("Script.property");
        for (std::size_t previous = 0; previous < index; ++previous)
            if (a_script.properties[previous].propertyId == property.propertyId)
                return invalid("Script.property_duplicate");
    }
    return Result<void>::success();
}

Result<void> validate_script_type(const ScriptTypeDescriptor &a_type)
{
    const auto type = a_type.metadata();
    if (!is_valid_script_id(type.typeId, true) || !valid_label(a_type.displayName) || type.schemaVersion == 0 ||
        a_type.properties.size() > k_maxScriptProperties)
        return invalid("Script.type");
    for (std::size_t index = 0; index < a_type.properties.size(); ++index)
    {
        const auto &property = a_type.properties[index];
        const auto field = property.metadata();
        if (!is_valid_script_id(field.id) || !valid_label(property.displayName) ||
            field.kind == PropertyValueKind::Invalid || !script_property_accepts(property, property.default_value()) ||
            (property.kind != ScriptPropertyKind::Enum && !property.options.empty()) ||
            (property.assetKind != ScriptAssetKind::Any &&
             (property.kind != ScriptPropertyKind::Asset ||
              (!is_loadable_script_asset_kind(property.assetKind) && !is_script_table_kind(property.assetKind) &&
               property.assetKind != ScriptAssetKind::Audio && property.assetKind != ScriptAssetKind::Effect))) ||
            property.options.size() > k_maxScriptPropertyOptions)
            return invalid("Script.type_property");
        for (std::size_t option = 0; option < property.options.size(); ++option)
        {
            const auto &current = property.options[option];
            if (!is_valid_script_id(current.id) || !valid_label(current.displayName))
            {
                return invalid("Script.type_property_option");
            }
            for (std::size_t previous = 0; previous < option; ++previous)
            {
                if (property.options[previous].id == current.id)
                {
                    return invalid("Script.type_property_option_duplicate");
                }
            }
        }
        for (std::size_t previous = 0; previous < index; ++previous)
            if (a_type.properties[previous].propertyId == property.propertyId)
                return invalid("Script.type_property_duplicate");
    }
    return Result<void>::success();
}

const ScriptPropertyDescriptor *ScriptTypeDescriptor::find_property(std::string_view a_id) const noexcept
{
    const auto found = std::find_if(properties.begin(), properties.end(),
                                    [&](const auto &a_property) { return a_property.propertyId == a_id; });
    return found == properties.end() ? nullptr : &*found;
}

ScriptPropertyCompatibility check_saved_script_property(const ScriptPropertyDescriptor *a_property,
                                                          ScriptPropertyKind a_savedKind) noexcept
{
    if (!a_property)
    {
        return ScriptPropertyCompatibility::Missing;
    }
    if (a_property->kind != a_savedKind)
    {
        return ScriptPropertyCompatibility::KindChanged;
    }
    if (!a_property->access.isPersistent)
    {
        return ScriptPropertyCompatibility::NoLongerPersistent;
    }
    return ScriptPropertyCompatibility::Compatible;
}

Result<void> validate_script_binding(const ScriptDescriptor &a_script, const ScriptTypeDescriptor &a_type)
{
    auto valid = validate_script(a_script);
    if (!valid.has_value())
    {
        return valid;
    }
    if (!a_type.metadata().accepts({a_script.typeId, a_script.schemaVersion}))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument,
                                      "Script.schema_mismatch:" + a_script.typeId + ":" +
                                          std::to_string(a_script.schemaVersion) + ":" + a_type.typeId + ":" +
                                          std::to_string(a_type.schemaVersion)});
    }
    for (const auto &property : a_script.properties)
    {
        const auto *metadata = a_type.find_property(property.propertyId);
        switch (check_saved_script_property(metadata, property.kind))
        {
        case ScriptPropertyCompatibility::Missing:
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "Script.property_removed:" + property.propertyId});
        case ScriptPropertyCompatibility::KindChanged:
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "Script.property_kind_changed:" + property.propertyId});
        case ScriptPropertyCompatibility::NoLongerPersistent:
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "Script.property_not_persistent:" + property.propertyId});
        case ScriptPropertyCompatibility::Compatible:
            if (!script_property_accepts(*metadata, property))
            {
                if (property.kind == ScriptPropertyKind::Asset)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument,
                        "Script.asset_kind_mismatch:" + property.propertyId + ":" + property.text});
                }
                return Result<void>::failure(
                    {ErrorCategory::InvalidArgument, "Script.property_option_removed:" + property.propertyId});
            }
            break;
        }
    }
    return Result<void>::success();
}

Result<ScriptDescriptor> resolve_script_descriptor(const ScriptDescriptor &a_saved, const ScriptTypeDescriptor *a_type,
                                                    ScriptPropertyScope a_scope)
{
    try
    {
        if (!a_type)
        {
            return Result<ScriptDescriptor>::failure(
                {ErrorCategory::InvalidArgument, "Script.type_missing:" + a_saved.typeId});
        }
        // 型は登録時に検証済み。値の省略と、移行が必要な未解決項目を区別する
        auto valid = validate_script_binding(a_saved, *a_type);
        if (!valid.has_value())
        {
            return Result<ScriptDescriptor>::failure(std::move(*valid.try_error()));
        }

        ScriptDescriptor resolved{a_saved.instanceId, a_saved.typeId, a_type->schemaVersion, a_saved.isEnabled, {}};
        resolved.properties.reserve(a_type->properties.size());
        for (const auto &property : a_type->properties)
        {
            const auto metadata = property.metadata();
            if ((a_scope == ScriptPropertyScope::Persistent && !metadata.access.isPersistent) ||
                (a_scope == ScriptPropertyScope::Editable && !metadata.access.can_edit_saved_value()))
            {
                continue;
            }

            // 表示名や宣言順の変更は設定に影響させず、未指定の ID だけに既定値を補う
            const auto saved = std::ranges::find(a_saved.properties, metadata.id, &ScriptPropertyValue::propertyId);
            resolved.properties.push_back(saved == a_saved.properties.end() ? property.default_value() : *saved);
        }
        return Result<ScriptDescriptor>::success(std::move(resolved));
    }
    catch (const std::bad_alloc &)
    {
        return Result<ScriptDescriptor>::failure({ErrorCategory::PlatformFailure, "Script.resolve.allocation"});
    }
}

Result<void> validate_script_property_edit(const ScriptDescriptor &a_script, const ScriptTypeDescriptor &a_type,
                                           const ScriptPropertyValue &a_value)
{
    auto compatible = validate_script_binding(a_script, a_type);
    if (!compatible.has_value())
    {
        return compatible;
    }
    const auto *found = a_type.find_property(a_value.propertyId);
    if (!found || !script_property_accepts(*found, a_value))
    {
        return invalid("Script.property_mismatch");
    }
    if (!found->can_edit())
    {
        return invalid("Script.property_read_only");
    }
    return Result<void>::success();
}

Result<void> apply_script_property_edit(ScriptDescriptor &a_script, const ScriptTypeDescriptor &a_type,
                                        const ScriptPropertyValue &a_value)
{
    auto editable = validate_script_property_edit(a_script, a_type, a_value);
    if (!editable.has_value())
    {
        return editable;
    }
    // 新しい保存値の複写が失敗しても、既存値と Schema を先に変更しない
    auto value = a_value;
    const auto found = std::find_if(a_script.properties.begin(), a_script.properties.end(),
                                    [&](const auto &a_property) { return a_property.propertyId == value.propertyId; });
    if (found == a_script.properties.end())
    {
        a_script.properties.push_back(std::move(value));
    }
    else
    {
        *found = std::move(value);
    }
    a_script.schemaVersion = a_type.schemaVersion;
    return Result<void>::success();
}
} // namespace cue

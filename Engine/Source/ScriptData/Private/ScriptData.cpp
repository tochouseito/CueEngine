#include <ScriptData/ScriptData.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>

namespace cue
{
namespace
{
/// @brief 表示文字列の容量と制御文字を検証し、通信 / File 境界で同じ規則を使う
bool valid_label(std::string_view a_value) noexcept
{
    return !a_value.empty() && a_value.size() <= 256 && is_valid_utf8_text(a_value) &&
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

Result<void> validate_script(const ScriptDescriptor &a_script)
{
    if (!is_valid_uuid_text(a_script.instanceId) || !is_valid_script_id(a_script.typeId, true) ||
        a_script.schemaVersion == 0 || a_script.properties.size() > k_maxScriptProperties)
        return invalid("Script.descriptor");
    for (std::size_t index = 0; index < a_script.properties.size(); ++index)
    {
        const auto &property = a_script.properties[index];
        if (!is_valid_script_id(property.propertyId) ||
            (property.kind != ScriptPropertyKind::Number && property.kind != ScriptPropertyKind::Boolean) ||
            !std::isfinite(property.number))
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
            field.kind == PropertyValueKind::Invalid ||
            !std::isfinite(property.defaultNumber))
            return invalid("Script.type_property");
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
    if (a_script.typeId != a_type.typeId || a_script.schemaVersion > a_type.schemaVersion)
    {
        return invalid("Script.schema_mismatch");
    }
    for (const auto &property : a_script.properties)
    {
        switch (check_saved_script_property(a_type.find_property(property.propertyId), property.kind))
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
            break;
        }
    }
    return Result<void>::success();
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
    if (!found || found->kind != a_value.kind || !std::isfinite(a_value.number))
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

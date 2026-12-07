#include <Scene/Scene.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <new>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Assets/AssetPack.h>
#include <Assets/ResourceManager.h>
#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>
#include <Math/Projection.h>
#include <Platform/FileSystem.h>
#include <Scene/Prefab.h>
#include <Scene/TransformMetadata.h>

namespace cue
{
namespace
{
constexpr std::array<std::string_view, 3> k_sceneKeys{"formatVersion", "sceneId", "name"};
constexpr std::array<std::string_view, 3> k_prefabKeys{"prefabVersion", "prefabId", "name"};
constexpr std::array<std::string_view, 8> k_objectKeys{"name",
                                                        "active",
                                                        "camera.projection",
                                                        "camera.fovYRadians",
                                                        "camera.near",
                                                        "camera.far",
                                                        "mesh.assetId",
                                                        "material.assetId"};
constexpr auto k_transformKeys = []
{
    std::array<std::string_view, k_transformFields.size()> keys{};
    for (std::size_t index = 0; index < keys.size(); ++index)
    {
        keys[index] = k_transformFields[index].property.id;
    }
    return keys;
}();

/// @brief 一つの Script の必須項目を追跡し、不完全・重複項目を既定値で補完しない
struct ParsedScript final
{
    ScriptDescriptor descriptor;
    unsigned fields = 0;
};

constexpr std::array<std::pair<ScriptPropertyKind, std::string_view>, 11> k_scriptPropertyTags{{
    {ScriptPropertyKind::Number, "number"}, {ScriptPropertyKind::Boolean, "boolean"},
    {ScriptPropertyKind::String, "string"}, {ScriptPropertyKind::Enum, "enum"},
    {ScriptPropertyKind::Vector2, "vector2"}, {ScriptPropertyKind::Vector3, "vector3"},
    {ScriptPropertyKind::Vector4, "vector4"}, {ScriptPropertyKind::Scene, "scene"},
    {ScriptPropertyKind::Prefab, "prefab"}, {ScriptPropertyKind::Asset, "asset"},
    {ScriptPropertyKind::Object, "object"}}};

/// @brief 行の Trim と衝突しない書式から Script の値を読む。未知の型 Tag を拒否する
bool read_script_property(ScriptPropertyValue &a_property, std::string_view a_value)
{
    const auto separator = a_value.find(':');
    const auto type = std::ranges::find(k_scriptPropertyTags, a_value.substr(0, separator),
                                        &decltype(k_scriptPropertyTags)::value_type::second);
    if (separator == std::string_view::npos || type == k_scriptPropertyTags.end())
    {
        return false;
    }
    a_property.kind = type->first;
    a_value.remove_prefix(separator + 1);
    if (a_property.kind == ScriptPropertyKind::Number)
    {
        const auto parsed = std::from_chars(a_value.data(), a_value.data() + a_value.size(), a_property.number,
                                            std::chars_format::general);
        return parsed.ec == std::errc{} && parsed.ptr == a_value.data() + a_value.size();
    }
    if (a_property.kind == ScriptPropertyKind::Boolean)
    {
        a_property.boolean = a_value == "true";
        return a_property.boolean || a_value == "false";
    }
    if (const auto count = script_vector_size(a_property.kind); count != 0)
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            const auto comma = a_value.find(',');
            const auto axis = a_value.substr(0, comma);
            const auto parsed = std::from_chars(axis.data(), axis.data() + axis.size(), a_property.vector[index],
                                                std::chars_format::general);
            if (parsed.ec != std::errc{} || parsed.ptr != axis.data() + axis.size() ||
                ((comma == std::string_view::npos) != (index + 1 == count)))
            {
                return false;
            }
            a_value.remove_prefix(axis.size() + (comma != std::string_view::npos));
        }
        return true;
    }
    if (a_property.kind == ScriptPropertyKind::String)
    {
        if (a_value.size() % 2 != 0 || a_value.size() > k_maxScriptPropertyTextBytes * 2)
        {
            return false;
        }
        a_property.text.reserve(a_value.size() / 2);
        while (!a_value.empty())
        {
            unsigned byte = 0;
            const auto parsed = std::from_chars(a_value.data(), a_value.data() + 2, byte, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != a_value.data() + 2)
            {
                return false;
            }
            a_property.text.push_back(static_cast<char>(byte));
            a_value.remove_prefix(2);
        }
        return true;
    }
    a_property.text = a_value;
    return true;
}

/// @brief Script Key を所有値へ読む。型の解決は行わず、未知の Script 設定も保持する
Result<void> store_script(std::vector<ParsedScript> &a_scripts, std::string_view a_key, std::string_view a_value)
{
    a_key.remove_prefix(7);
    const auto separator = a_key.find('.');
    if (separator == std::string_view::npos || !is_valid_uuid_text(a_key.substr(0, separator)) || a_value.empty())
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_key"});
    const auto id = a_key.substr(0, separator);
    a_key.remove_prefix(separator + 1);
    auto found = std::find_if(a_scripts.begin(), a_scripts.end(),
                              [&](const auto &a_script) { return a_script.descriptor.instanceId == id; });
    if (found == a_scripts.end())
    {
        if (a_scripts.size() >= k_maxScriptsPerObject)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_limit"});
        a_scripts.emplace_back();
        found = a_scripts.end() - 1;
        found->descriptor.instanceId = id;
    }
    auto &script = found->descriptor;
    unsigned field = 0;
    if (a_key == "typeId")
    {
        field = 1;
        script.typeId = a_value;
    }
    else if (a_key == "schemaVersion")
    {
        field = 2;
        const auto parsed = std::from_chars(a_value.data(), a_value.data() + a_value.size(), script.schemaVersion);
        if (parsed.ec != std::errc{} || parsed.ptr != a_value.data() + a_value.size())
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_schema"});
    }
    else if (a_key == "enabled")
    {
        field = 4;
        if (a_value != "true" && a_value != "false")
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_enabled"});
        script.isEnabled = a_value == "true";
    }
    else if (a_key.starts_with("property."))
    {
        ScriptPropertyValue property;
        property.propertyId = a_key.substr(9);
        if (script.properties.size() >= k_maxScriptProperties ||
            std::any_of(script.properties.begin(), script.properties.end(),
                        [&](const auto &a_property) { return a_property.propertyId == property.propertyId; }))
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_property_duplicate_or_limit"});
        if (!read_script_property(property, a_value) || !is_valid_script_property_value(property))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_property_value"});
        }
        script.properties.push_back(std::move(property));
        return Result<void>::success();
    }
    else
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_field"});
    if (found->fields & field)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_duplicate"});
    found->fields |= field;
    return Result<void>::success();
}

/// @brief 区切りの Space / Tab / CR を除く。表示名自身の前後空白は Schema でも拒否する
std::string_view trim(std::string_view a_value) noexcept
{
    const auto first = a_value.find_first_not_of(" \t\r");
    return first == std::string_view::npos ? std::string_view{}
                                           : a_value.substr(first, a_value.find_last_not_of(" \t\r") - first + 1);
}

/// @brief File と所有 Descriptor で同じ表示名の制約を使う
bool valid_name(std::string_view a_name) noexcept
{
    return !a_name.empty() && a_name.size() <= 256 && trim(a_name) == a_name && is_valid_utf8_text(a_name) &&
           std::none_of(a_name.begin(), a_name.end(),
                        [](unsigned char a_value) { return a_value < 0x20 || a_value == 0x7f; });
}

/// @brief 既知 Key の重複・欠損値・未知項目を拒否して値を借用する
template <std::size_t Count>
Result<void> store_value(const std::array<std::string_view, Count> &a_keys,
                         std::array<std::string_view, Count> &a_values, std::string_view a_key,
                         std::string_view a_value)
{
    const auto found = std::find(a_keys.begin(), a_keys.end(), a_key);
    if (found == a_keys.end() || a_value.empty())
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.key:" + std::string(a_key)});
    const auto index = static_cast<std::size_t>(found - a_keys.begin());
    if (!a_values[index].empty())
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.duplicate_key:" + std::string(a_key)});
    a_values[index] = a_value;
    return Result<void>::success();
}

/// @brief 数値を Locale 非依存で完全に読み、NaN / Infinity / 範囲外・余剰成分を拒否する
template <std::size_t Count> Result<std::array<float, Count>> parse_numbers(std::string_view a_text)
{
    std::array<float, Count> values{};
    for (std::size_t index = 0; index < Count; ++index)
    {
        const auto comma = a_text.find(',');
        if ((index + 1 < Count && comma == std::string_view::npos) ||
            (index + 1 == Count && comma != std::string_view::npos))
            return Result<std::array<float, Count>>::failure({ErrorCategory::InvalidArgument, "Scene.numeric_count"});
        const auto part = trim(a_text.substr(0, comma));
        if (part.empty())
            return Result<std::array<float, Count>>::failure({ErrorCategory::InvalidArgument, "Scene.numeric_value"});
        const auto parsed =
            std::from_chars(part.data(), part.data() + part.size(), values[index], std::chars_format::general);
        if (parsed.ec != std::errc{} || parsed.ptr != part.data() + part.size() || !std::isfinite(values[index]))
            return Result<std::array<float, Count>>::failure({ErrorCategory::InvalidArgument, "Scene.numeric_value"});
        if (comma != std::string_view::npos)
            a_text.remove_prefix(comma + 1);
    }
    return Result<std::array<float, Count>>::success(values);
}

/// @brief 一つの Object を完成させる。Transform の一部だけを既定値で補完しない
Result<void> finish_object(SceneDescriptor &a_scene, std::string_view a_id,
                           const std::array<std::string_view, k_objectKeys.size()> &a_values,
                           const std::array<std::string_view, k_transformKeys.size()> &a_transform,
                           const std::vector<ParsedScript> &a_scripts)
{
    if (a_id.empty())
        return Result<void>::success();
    if (a_values[0].empty() || (!a_values[1].empty() && a_values[1] != "true" && a_values[1] != "false"))
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.object_fields"});
    SceneObjectDescriptor object{std::string(a_id), std::string(a_values[0]), a_values[1] != "false", {}};
    if (std::ranges::any_of(a_transform, [](auto a_value) { return !a_value.empty(); }))
    {
        math::floatTransform transform;
        for (std::size_t index = 0; index < k_transformFields.size(); ++index)
        {
            const auto &field = k_transformFields[index];
            if (!field.property.access.isPersistent)
            {
                continue;
            }
            // Transform がある場合は既存形式と同じく全保存項目を要求する
            bool written = false;
            if (field.property.kind == PropertyValueKind::Quaternion)
            {
                const auto values = parse_numbers<4>(a_transform[index]);
                if (const auto *v = values.try_value())
                {
                    written = field.write(transform, math::floatQuaternion{(*v)[0], (*v)[1], (*v)[2], (*v)[3]});
                }
            }
            else
            {
                const auto values = parse_numbers<3>(a_transform[index]);
                if (const auto *v = values.try_value())
                {
                    written = field.write(transform, math::float3{(*v)[0], (*v)[1], (*v)[2]});
                }
            }
            if (!written)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.transform_fields"});
            }
        }
        object.transform = transform;
    }
    if (!a_values[2].empty() || !a_values[3].empty() || !a_values[4].empty() || !a_values[5].empty())
    {
        // Component の一部だけを既定値で補完せず、未知の投影方式も拒否する
        auto fov = parse_numbers<1>(a_values[3]);
        auto nearClip = parse_numbers<1>(a_values[4]);
        auto farClip = parse_numbers<1>(a_values[5]);
        if (a_values[2] != "perspective" || !fov.has_value() || !nearClip.has_value() || !farClip.has_value())
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.camera_fields"});
        object.camera =
            SceneCameraDescriptor{(*fov.try_value())[0], (*nearClip.try_value())[0], (*farClip.try_value())[0]};
    }
    if (!a_values[6].empty())
        object.mesh = SceneMeshDescriptor{std::string(a_values[6])};
    if (!a_values[7].empty())
        object.material = SceneMaterialDescriptor{std::string(a_values[7])};
    for (const auto &script : a_scripts)
    {
        if (script.fields != 7)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_required_fields"});
        object.scripts.push_back(script.descriptor);
    }
    if (a_scene.objects.size() >= Scene::k_maxObjects)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.object_limit"});
    a_scene.objects.push_back(std::move(object));
    return Result<void>::success();
}

/// @brief float の round-trip 桁数で出力する。Scene の検証済み有限値だけを受け取る
void append_number(std::string &a_text, float a_value)
{
    std::array<char, 64> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), a_value,
                                         std::chars_format::general, std::numeric_limits<float>::max_digits10);
    a_text.append(buffer.data(), converted.ptr);
}

/// @brief Script の値を型 Tag とともに書く。String は前後の空白を失わない UTF-8 の Hex 表現で保存する
void append_script_property(std::string &a_text, const ScriptPropertyValue &a_value)
{
    const auto kind = std::ranges::find(k_scriptPropertyTags, a_value.kind,
                                        &decltype(k_scriptPropertyTags)::value_type::first);
    a_text += kind->second;
    a_text += ':';
    if (a_value.kind == ScriptPropertyKind::Number)
    {
        std::array<char, 64> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), a_value.number,
                                              std::chars_format::general, std::numeric_limits<double>::max_digits10);
        a_text.append(buffer.data(), converted.ptr);
    }
    else if (a_value.kind == ScriptPropertyKind::Boolean)
    {
        a_text += a_value.boolean ? "true" : "false";
    }
    else if (const auto count = script_vector_size(a_value.kind); count != 0)
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            if (index != 0)
            {
                a_text += ',';
            }
            append_number(a_text, a_value.vector[index]);
        }
    }
    else if (a_value.kind == ScriptPropertyKind::String)
    {
        constexpr std::string_view k_hex = "0123456789abcdef";
        for (const unsigned char byte : a_value.text)
        {
            a_text += k_hex[byte >> 4];
            a_text += k_hex[byte & 15];
        }
    }
    else
    {
        a_text += a_value.text;
    }
    a_text += '\n';
}

/// @brief v5 を必要とする型が保存されているか調べる
bool has_extended_properties(const ScriptDescriptor &a_script)
{
    return std::ranges::any_of(a_script.properties, [](const ScriptPropertyValue &a_property)
    {
        return a_property.kind != ScriptPropertyKind::Number && a_property.kind != ScriptPropertyKind::Boolean;
    });
}

/// @brief Component の既知成分を comma 区切りで Serialize する
template <typename... T> void append_values(std::string &a_text, std::string_view a_key, T... a_values)
{
    a_text += a_key;
    a_text += '=';
    const std::array values{a_values...};
    for (std::size_t index = 0; index < values.size(); ++index)
    {
        if (index)
            a_text += ',';
        append_number(a_text, values[index]);
    }
    a_text += '\n';
}
/// @brief Scene と Prefab に共通の親索引を生成し、欠落と循環を検証する
Result<std::vector<std::optional<std::size_t>>> resolve_parents(const SceneDescriptor &a_descriptor)
{
    using parentResult = Result<std::vector<std::optional<std::size_t>>>;
    const auto &objects = a_descriptor.objects;
    if (std::ranges::none_of(objects, [](const auto &a_object) { return a_object.parentObjectId.has_value(); }))
    {
        return parentResult::success({});
    }
    std::unordered_map<std::string_view, std::size_t> byId;
    byId.reserve(objects.size());
    for (std::size_t index = 0; index < objects.size(); ++index)
    {
        byId.emplace(objects[index].objectId, index);
    }
    std::vector<std::optional<std::size_t>> parents(objects.size());
    for (std::size_t index = 0; index < objects.size(); ++index)
    {
        const auto &parentId = objects[index].parentObjectId;
        if (!parentId)
        {
            continue;
        }
        const auto parent = byId.find(*parentId);
        if (parent == byId.end())
        {
            return parentResult::failure({ErrorCategory::InvalidArgument,
                                          "Scene.parent_missing:" + *parentId});
        }
        parents[index] = parent->second;
    }
    // 深い親参照でも呼出 Stack を消費せず、確定済みの経路は再走査しない
    enum class Visit { New, Visiting, Complete };
    std::vector<Visit> states(objects.size(), Visit::New);
    for (std::size_t index = 0; index < objects.size(); ++index)
    {
        auto node = std::optional{index};
        while (node && states[*node] == Visit::New)
        {
            states[*node] = Visit::Visiting;
            node = parents[*node];
        }
        if (node && states[*node] == Visit::Visiting)
        {
            return parentResult::failure({ErrorCategory::InvalidArgument, "Scene.parent_cycle"});
        }
        for (node = index; node && states[*node] == Visit::Visiting; node = parents[*node])
        {
            states[*node] = Visit::Complete;
        }
    }
    return parentResult::success(std::move(parents));
}
} // namespace

Scene::Scene(SceneDescriptor a_descriptor, std::vector<std::optional<std::size_t>> a_parents)
    : m_descriptor(std::move(a_descriptor)), m_parents(std::move(a_parents))
{
}

Result<Scene> Scene::create(SceneDescriptor a_descriptor)
{
    try
    {
        if ((a_descriptor.formatVersion < 1 || a_descriptor.formatVersion > 5) ||
            !is_valid_uuid_text(a_descriptor.sceneId) || !valid_name(a_descriptor.name) ||
            a_descriptor.objects.size() > k_maxObjects)
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.descriptor"});
        std::unordered_set<std::string_view> ids;
        for (auto &object : a_descriptor.objects)
        {
            if (!is_valid_uuid_text(object.objectId) || !valid_name(object.name) || !ids.insert(object.objectId).second)
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.object_identity"});
            // Transform が丸ごと省略された旧 Scene / Prefab では単位姿勢を使う
            if (!object.transform)
            {
                object.transform.emplace();
            }
            auto matrix = object.transform->to_matrix();
            if (!matrix.has_value())
            {
                return Result<Scene>::failure(*matrix.try_error());
            }
            if (object.camera)
            {
                const auto &camera = *object.camera;
                auto projection =
                    math::perspective_rh_zo(camera.verticalFovRadians, 1.0f, camera.nearClip, camera.farClip);
                if (!projection.has_value())
                    return Result<Scene>::failure(*projection.try_error());
                auto view = math::view_from_transform(*object.transform);
                if (!view.has_value())
                    return Result<Scene>::failure(*view.try_error());
            }
            if (object.mesh && !is_valid_mesh_asset_id(object.mesh->assetId))
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_asset"});
            if (object.material)
            {
                if (!object.mesh || !is_valid_asset_id(object.material->assetId))
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.material_asset"});
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, 3u);
            }
            if (object.scripts.size() > k_maxScriptsPerObject)
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.script_limit"});
            std::unordered_set<std::string_view> scriptIds;
            for (const auto &script : object.scripts)
            {
                auto valid = validate_script(script);
                if (!valid.has_value())
                    return Result<Scene>::failure(*valid.try_error());
                if (!is_valid_uuid_text(script.instanceId) || !scriptIds.insert(script.instanceId).second)
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.script_identity"});
                if (has_extended_properties(script))
                {
                    a_descriptor.formatVersion = 5;
                }
            }
            // 新しい項目を旧 Reader が無視することを避け、Script を持つ形式を明示する
            if (!object.scripts.empty() && a_descriptor.formatVersion == 1)
                a_descriptor.formatVersion = 2;
        }
        auto parents = resolve_parents(a_descriptor);
        if (!parents.has_value())
        {
            return Result<Scene>::failure(*parents.try_error());
        }
        if (!parents.try_value()->empty())
        {
            a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, 4u);
        }
        return Result<Scene>::success(Scene(std::move(a_descriptor), parents.take_value()));
    }
    catch (const std::bad_alloc &)
    {
        return Result<Scene>::failure({ErrorCategory::PlatformFailure, "Scene.create.allocation"});
    }
}

namespace
{
/// @brief Scene と Prefab のヘッダーを区別し、Object と親参照を共通の定義に読む
Result<SceneDescriptor> parse_objects(std::string_view a_text, bool a_isPrefab = false)
{
    using parseResult = Result<SceneDescriptor>;
    try
    {
        if (a_text.size() > Scene::k_maxFileBytes || !is_valid_utf8_text(a_text))
            return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.text"});
        if (a_text.starts_with("\xef\xbb\xbf"))
            a_text.remove_prefix(3);
        SceneDescriptor descriptor;
        const auto &headerKeys = a_isPrefab ? k_prefabKeys : k_sceneKeys;
        std::array<std::string_view, k_sceneKeys.size()> header{};
        std::array<std::string_view, k_objectKeys.size()> object{};
        std::array<std::string_view, k_transformKeys.size()> transform{};
        std::vector<ParsedScript> scripts;
        std::string_view objectId;
        std::string_view parentId;
        bool hasScripts = false;
        bool hasParents = false;
        const auto finish = [&]
        {
            auto finished = finish_object(descriptor, objectId, object, transform, scripts);
            if (finished.has_value() && !parentId.empty())
            {
                descriptor.objects.back().parentObjectId.emplace(parentId);
                hasParents = true;
                parentId = {};
            }
            return finished;
        };
        for (std::size_t offset = 0; offset < a_text.size();)
        {
            const auto newline = a_text.find('\n', offset);
            const auto end = newline == std::string_view::npos ? a_text.size() : newline;
            const auto line = trim(a_text.substr(offset, end - offset));
            offset = end == a_text.size() ? end : end + 1;
            if (line.empty() || line.starts_with('#'))
                continue;
            if (line.starts_with('['))
            {
                if (!line.starts_with("[object ") || !line.ends_with(']'))
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.object_section"});
                auto finished = finish();
                if (!finished.has_value())
                    return parseResult::failure(*finished.try_error());
                objectId = trim(line.substr(8, line.size() - 9));
                if (!is_valid_uuid_text(objectId))
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.object_id"});
                object = {};
                transform = {};
                scripts.clear();
                continue;
            }
            const auto separator = line.find('=');
            if (separator == std::string_view::npos)
                return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.syntax"});
            const auto key = trim(line.substr(0, separator));
            const auto value = trim(line.substr(separator + 1));
            if (!objectId.empty())
            {
                const auto field = std::ranges::find(k_transformKeys, key);
                if (field != k_transformKeys.end())
                {
                    const auto index = static_cast<std::size_t>(field - k_transformKeys.begin());
                    if (!k_transformFields[index].property.access.isPersistent)
                    {
                        return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.key:" + std::string(key)});
                    }
                    auto stored = store_value(k_transformKeys, transform, key, value);
                    if (!stored.has_value())
                    {
                        return parseResult::failure(*stored.try_error());
                    }
                    continue;
                }
            }
            if (!objectId.empty() && key == "parent")
            {
                if (!parentId.empty() || !is_valid_uuid_text(value))
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, a_isPrefab ? "Prefab.parent_id" : "Scene.parent_id"});
                }
                parentId = value;
                continue;
            }
            if (!objectId.empty() && key.starts_with("script."))
            {
                if (a_isPrefab && header[0] != "2")
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Prefab.script_component"});
                }
                auto stored = store_script(scripts, key, value);
                if (!stored.has_value())
                    return parseResult::failure(*stored.try_error());
                hasScripts = true;
                continue;
            }
            auto stored = objectId.empty() ? store_value(headerKeys, header, key, value)
                                           : store_value(k_objectKeys, object, key, value);
            if (!stored.has_value())
                return parseResult::failure(*stored.try_error());
        }
        auto finished = finish();
        if (!finished.has_value())
            return parseResult::failure(*finished.try_error());
        for (std::size_t index = 0; index < header.size(); ++index)
            if (header[index].empty())
                return parseResult::failure(
                    {ErrorCategory::InvalidArgument, "Scene.missing:" + std::string(headerKeys[index])});
        const bool hasMaterials = std::ranges::any_of(descriptor.objects, [](const SceneObjectDescriptor &a_object)
                                                       { return a_object.material.has_value(); });
        if (a_isPrefab)
        {
            if ((header[0] != "1" && header[0] != "2") || descriptor.objects.empty())
            {
                return parseResult::failure({ErrorCategory::InvalidArgument, "Prefab.descriptor"});
            }
            descriptor.formatVersion = header[0] == "2" ? 5u : hasMaterials ? 3u : 1u;
        }
        else
        {
            const bool hasExtended = std::ranges::any_of(descriptor.objects, [](const SceneObjectDescriptor &a_object)
            {
                return std::ranges::any_of(a_object.scripts, has_extended_properties);
            });
            if ((header[0].size() != 1 || header[0].front() < '1' || header[0].front() > '5') ||
                (header[0] == "1" && hasScripts) || ((header[0] == "1" || header[0] == "2") && hasMaterials) ||
                ((header[0] != "4" && header[0] != "5") && hasParents) || (header[0] != "5" && hasExtended))
            {
                return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.formatVersion"});
            }
            descriptor.formatVersion = static_cast<std::uint32_t>(header[0].front() - '0');
        }
        descriptor.sceneId = header[1];
        descriptor.name = header[2];
        return parseResult::success(std::move(descriptor));
    }
    catch (const std::bad_alloc &)
    {
        return parseResult::failure({ErrorCategory::PlatformFailure, "Scene.parse.allocation"});
    }
}
} // namespace

Result<Scene> Scene::parse(std::string_view a_text)
{
    auto parsed = parse_objects(a_text);
    return parsed.has_value() ? create(parsed.take_value()) : Result<Scene>::failure(*parsed.try_error());
}

Prefab::Prefab(Scene a_objects) : m_objects(std::move(a_objects))
{
}

Result<Prefab> Prefab::parse(std::string_view a_text)
{
    auto parsed = parse_objects(a_text, true);
    if (!parsed.has_value())
    {
        return Result<Prefab>::failure(*parsed.try_error());
    }
    auto scene = Scene::create(parsed.take_value());
    if (!scene.has_value())
    {
        auto error = *scene.try_error();
        if (error.operation.starts_with("Scene.parent_"))
        {
            error.operation.replace(0, 5, "Prefab");
        }
        return Result<Prefab>::failure(std::move(error));
    }
    return Result<Prefab>::success(Prefab(scene.take_value()));
}

const Scene &Prefab::objects() const noexcept
{
    return m_objects;
}

std::span<const std::optional<std::size_t>> Prefab::parents() const noexcept
{
    return m_objects.parents();
}

std::span<const std::optional<std::size_t>> Scene::parents() const noexcept
{
    return m_parents;
}

Result<Scene> Scene::load(IFileSystem &a_files, const Path &a_file)
{
    try
    {
        auto file = a_files.absolute_path(a_file);
        if (!file.has_value())
            return Result<Scene>::failure(*file.try_error());
        if (!file.try_value()->is_absolute() || file.try_value()->extension() != ".cuescene")
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.extension"});
        auto bytes = a_files.read_all(*file.try_value(), k_maxFileBytes);
        if (!bytes.has_value())
            return Result<Scene>::failure(*bytes.try_error());
        const auto &data = *bytes.try_value();
        return parse(std::string_view(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size()));
    }
    catch (const std::bad_alloc &)
    {
        return Result<Scene>::failure({ErrorCategory::PlatformFailure, "Scene.load.allocation"});
    }
}

Result<Scene> Scene::load(const AssetPack &a_pack, const AssetId &a_id)
{
    try
    {
        const auto bytes = a_pack.read_scene_buffer(a_id);
        if (!bytes.has_value())
            return Result<Scene>::failure(*bytes.try_error());
        const auto entry = a_pack.lookup(a_id);
        if (!entry.has_value())
            return Result<Scene>::failure(*entry.try_error());
        return parse_packed(bytes.try_value()->bytes(), a_id, (*entry.try_value())->dependencies);
    }
    catch (const std::bad_alloc &)
    {
        return Result<Scene>::failure({ErrorCategory::PlatformFailure, "Scene.pack_load.allocation"});
    }
}

namespace
{
/// @brief Object が参照する型付き Asset と、Package に列挙された直接依存を照合する
Result<void> verify_object_dependencies(const SceneDescriptor &a_descriptor, std::span<const AssetId> a_dependencies,
                                        std::string_view a_kind)
{
    // 組み込み Cube は Pack の行を持たない。Project 内の直接参照だけを索引と照合する
    std::unordered_set<std::string_view> models;
    std::unordered_set<std::string_view> materials;
    for (const auto &object : a_descriptor.objects)
    {
        if (object.mesh && object.mesh->assetId != k_cubeMeshId)
        {
            models.insert(object.mesh->assetId);
        }
        if (object.material)
        {
            materials.insert(object.material->assetId);
        }
    }
    for (const auto &dependency : a_dependencies)
    {
        const bool matches = dependency.kind() == AssetKind::Model
                                 ? models.erase(dependency.text()) == 1
                                 : dependency.kind() == AssetKind::Material && materials.erase(dependency.text()) == 1;
        if (!matches)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                                          std::string(a_kind) + ".pack_dependency:" + dependency.text()});
        }
    }
    if (!models.empty() || !materials.empty())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument,
                                      std::string(a_kind) + ".pack_dependency_missing:" + a_descriptor.sceneId});
    }
    return Result<void>::success();
}
} // namespace

Result<Scene> Scene::parse_packed(std::span<const std::byte> a_bytes, const AssetId &a_id,
                                  std::span<const AssetId> a_dependencies)
{
    try
    {
        if (a_id.kind() != AssetKind::Scene)
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "AssetPack.scene_kind:" + a_id.text()});
        auto scene = parse({a_bytes.empty() ? "" : reinterpret_cast<const char *>(a_bytes.data()), a_bytes.size()});
        if (!scene.has_value())
            return scene;
        const auto &descriptor = scene.try_value()->descriptor();
        if (descriptor.sceneId != a_id.text())
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.pack_id:" + a_id.text()});

        auto dependencies = verify_object_dependencies(descriptor, a_dependencies, "Scene");
        return dependencies.has_value() ? std::move(scene) : Result<Scene>::failure(*dependencies.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<Scene>::failure({ErrorCategory::PlatformFailure, "Scene.pack_load.allocation"});
    }
}

Result<Prefab> Prefab::parse_resource(const PrefabResource &a_resource)
{
    using prefabResult = Result<Prefab>;
    try
    {
        const auto &bytes = a_resource.bytes;
        auto prefab = parse({bytes.empty() ? "" : reinterpret_cast<const char *>(bytes.data()), bytes.size()});
        if (!prefab.has_value())
        {
            return prefab;
        }
        const auto &descriptor = prefab.try_value()->objects().descriptor();
        if (descriptor.sceneId != a_resource.assetId)
        {
            return prefabResult::failure({ErrorCategory::InvalidArgument, "Prefab.pack_id:" + a_resource.assetId});
        }
        auto dependencies = verify_object_dependencies(descriptor, a_resource.dependencies, "Prefab");
        return dependencies.has_value() ? std::move(prefab) : prefabResult::failure(*dependencies.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return prefabResult::failure({ErrorCategory::PlatformFailure, "Prefab.pack_load.allocation"});
    }
}

Result<Prefab> Prefab::load(ResourceManager &a_assets, const AssetId &a_id, std::stop_token a_stop)
{
    auto resource = a_assets.load_prefab(a_id, a_stop);
    if (!resource.has_value())
    {
        return Result<Prefab>::failure(*resource.try_error());
    }
    return parse_resource(**resource.try_value());
}

Result<std::string> Scene::serialize() const
{
    try
    {
        std::string text = "formatVersion=" + std::to_string(m_descriptor.formatVersion) +
                           "\nsceneId=" + m_descriptor.sceneId + "\nname=" + m_descriptor.name + "\n";
        for (const auto &object : m_descriptor.objects)
        {
            text += "\n[object " + object.objectId + "]\nname=" + object.name +
                    "\nactive=" + (object.isActive ? "true\n" : "false\n");
            if (object.parentObjectId)
            {
                text += "parent=" + *object.parentObjectId + '\n';
            }
            if (object.transform)
            {
                for (const auto &field : k_transformFields)
                {
                    if (!field.property.access.isPersistent)
                    {
                        continue;
                    }
                    std::visit([&](const auto &a_value)
                    {
                        using valueType = std::remove_cvref_t<decltype(a_value)>;
                        if constexpr (std::is_same_v<valueType, math::floatQuaternion>)
                        {
                            append_values(text, field.property.id, a_value.x, a_value.y, a_value.z, a_value.w);
                        }
                        else
                        {
                            append_values(text, field.property.id, a_value.x, a_value.y, a_value.z);
                        }
                    }, field.read(*object.transform));
                }
            }
            if (object.camera)
            {
                text += "camera.projection=perspective\n";
                append_values(text, "camera.fovYRadians", object.camera->verticalFovRadians);
                append_values(text, "camera.near", object.camera->nearClip);
                append_values(text, "camera.far", object.camera->farClip);
            }
            if (object.mesh)
                text += "mesh.assetId=" + object.mesh->assetId + '\n';
            if (object.material)
                text += "material.assetId=" + object.material->assetId + '\n';
            for (const auto &script : object.scripts)
            {
                const std::string prefix = "script." + script.instanceId + '.';
                text += prefix + "typeId=" + script.typeId + '\n';
                text += prefix + "schemaVersion=" + std::to_string(script.schemaVersion) + '\n';
                text += prefix + "enabled=" + (script.isEnabled ? "true\n" : "false\n");
                for (const auto &property : script.properties)
                {
                    text += prefix + "property." + property.propertyId + '=';
                    append_script_property(text, property);
                }
            }
        }
        if (text.size() > k_maxFileBytes)
            return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Scene.serialize.size"});
        return Result<std::string>::success(std::move(text));
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::string>::failure({ErrorCategory::PlatformFailure, "Scene.serialize.allocation"});
    }
}

const SceneDescriptor &Scene::descriptor() const noexcept
{
    return m_descriptor;
}
} // namespace cue

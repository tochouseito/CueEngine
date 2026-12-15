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
#include <Assets/ModelAsset.h>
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
constexpr std::uint32_t k_prefabSourceSceneVersion = 7;
constexpr std::uint32_t k_lightingSceneVersion = 8;
constexpr std::uint32_t k_audioSceneVersion = 9;
constexpr std::uint32_t k_materialSlotSceneVersion = 10;
constexpr std::uint32_t k_modelMeshSceneVersion = 11;
constexpr std::uint32_t k_directionalLightSceneVersion = 12;
constexpr std::string_view k_pointLightPrefabVersion = "4";
constexpr std::string_view k_audioPrefabVersion = "5";
constexpr std::string_view k_materialSlotPrefabVersion = "6";
constexpr std::string_view k_modelMeshPrefabVersion = "7";
constexpr std::string_view k_directionalLightPrefabVersion = "8";
constexpr std::string_view k_materialSlotKey = "material.slot.";
constexpr std::array<std::string_view, 3> k_sceneKeys{"formatVersion", "sceneId", "name"};
constexpr std::array<std::string_view, 3> k_prefabKeys{"prefabVersion", "prefabId", "name"};
constexpr std::array<std::string_view, 2> k_ambientLightKeys{"ambientLight.color", "ambientLight.intensity"};
constexpr std::size_t k_modelMeshIndexField = 24;
constexpr std::size_t k_directionalLightField = k_modelMeshIndexField + 1;
constexpr std::array<std::string_view, k_directionalLightField + 2> k_objectKeys{
    "name", "active", "camera.projection", "camera.fovYRadians", "camera.near", "camera.far",
    "mesh.assetId", "material.assetId", "collider.shape", "collider.halfExtents", "collider.offset",
    "collider.radius", "collider.halfHeight", "collider.isTrigger", "rigidBody.motion", "rigidBody.mass",
    "rigidBody.useGravity", "pointLight.color", "pointLight.intensity", "pointLight.range",
    "audio.clipAssetId", "audio.volume", "audio.playOnStart", "audio.loop", "mesh.modelMeshIndex",
    "directionalLight.color", "directionalLight.intensity"};
constexpr std::array<std::string_view, 3> k_colliderShapes{"box", "sphere", "capsule"};
constexpr std::array<std::string_view, 3> k_rigidBodyMotions{"static", "kinematic", "dynamic"};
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

/// @brief 一部だけの Collider 設定は破損とみなし、形状によらず全保存項目を読み込む
Result<void> read_collider(SceneObjectDescriptor &a_object, std::span<const std::string_view, 6> a_values)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty))
    {
        return Result<void>::success();
    }
    const auto shape = std::ranges::find(k_colliderShapes, a_values[0]);
    const auto halfExtents = parse_numbers<3>(a_values[1]);
    const auto offset = parse_numbers<3>(a_values[2]);
    const auto radius = parse_numbers<1>(a_values[3]);
    const auto halfHeight = parse_numbers<1>(a_values[4]);
    if (shape == k_colliderShapes.end() || !halfExtents.has_value() || !offset.has_value() || !radius.has_value() ||
        !halfHeight.has_value() || (a_values[5] != "true" && a_values[5] != "false"))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.collider_fields"});
    }
    const auto &extentsValue = *halfExtents.try_value();
    const auto &offsetValue = *offset.try_value();
    a_object.collider = SceneColliderDescriptor{static_cast<SceneColliderShape>(shape - k_colliderShapes.begin()),
                                               {extentsValue[0], extentsValue[1], extentsValue[2]},
                                               {offsetValue[0], offsetValue[1], offsetValue[2]},
                                               radius.try_value()->front(), halfHeight.try_value()->front(),
                                               a_values[5] == "true"};
    return Result<void>::success();
}

/// @brief 剛体属性を所有値に変換する。既定値で不足項目を補わない
Result<void> read_rigid_body(SceneObjectDescriptor &a_object, std::span<const std::string_view, 3> a_values)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty))
    {
        return Result<void>::success();
    }
    const auto motion = std::ranges::find(k_rigidBodyMotions, a_values[0]);
    const auto mass = parse_numbers<1>(a_values[1]);
    if (motion == k_rigidBodyMotions.end() || !mass.has_value() ||
        (a_values[2] != "true" && a_values[2] != "false"))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.rigid_body_fields"});
    }
    a_object.rigidBody = SceneRigidBodyDescriptor{
        static_cast<SceneRigidBodyMotion>(motion - k_rigidBodyMotions.begin()), mass.try_value()->front(),
        a_values[2] == "true"};
    return Result<void>::success();
}

/// @brief 環境光を指定した Scene は色と強度を両方保存する
Result<void> read_ambient_light(SceneDescriptor &a_scene,
                                const std::array<std::string_view, k_ambientLightKeys.size()> &a_values)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty))
    {
        return Result<void>::success();
    }
    const auto color = parse_numbers<3>(a_values[0]);
    const auto intensity = parse_numbers<1>(a_values[1]);
    if (!color.has_value() || !intensity.has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.ambient_light_fields"});
    }
    const auto &rgb = *color.try_value();
    a_scene.ambientLight = SceneAmbientLightDescriptor{{rgb[0], rgb[1], rgb[2]}, intensity.try_value()->front()};
    return Result<void>::success();
}

/// @brief 点光源の保存項目を読み、不足項目を暗黙に補完しない
Result<void> read_point_light(SceneObjectDescriptor &a_object, std::span<const std::string_view, 3> a_values)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty))
    {
        return Result<void>::success();
    }
    const auto color = parse_numbers<3>(a_values[0]);
    const auto intensity = parse_numbers<1>(a_values[1]);
    const auto range = parse_numbers<1>(a_values[2]);
    if (!color.has_value() || !intensity.has_value() || !range.has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.point_light_fields"});
    }
    const auto &rgb = *color.try_value();
    a_object.pointLight = ScenePointLightDescriptor{
        {rgb[0], rgb[1], rgb[2]}, intensity.try_value()->front(), range.try_value()->front()};
    return Result<void>::success();
}

/// @brief 平行光源の色と強度を読み、片方だけの保存値は拒否する
Result<void> read_directional_light(SceneObjectDescriptor &a_object, std::span<const std::string_view, 2> a_values)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty))
    {
        return Result<void>::success();
    }
    const auto color = parse_numbers<3>(a_values[0]);
    const auto intensity = parse_numbers<1>(a_values[1]);
    if (!color.has_value() || !intensity.has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.directional_light_fields"});
    }
    const auto &rgb = *color.try_value();
    a_object.directionalLight = SceneDirectionalLightDescriptor{
        {rgb[0], rgb[1], rgb[2]}, intensity.try_value()->front()};
    return Result<void>::success();
}

/// @brief 音源参照の設定を読む。未割り当てでも音量と再生条件を保存する
Result<void> read_audio_source(SceneObjectDescriptor &a_object, std::span<const std::string_view, 4> a_values)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty))
    {
        return Result<void>::success();
    }
    const auto volume = parse_numbers<1>(a_values[1]);
    if (!volume.has_value() || (a_values[2] != "true" && a_values[2] != "false") ||
        (a_values[3] != "true" && a_values[3] != "false"))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.audio_source_fields"});
    }
    a_object.audioSource = SceneAudioSourceDescriptor{
        std::string(a_values[0]), volume.try_value()->front(), a_values[2] == "true", a_values[3] == "true"};
    return Result<void>::success();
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
    if (const auto value = a_values[k_modelMeshIndexField]; !value.empty())
    {
        std::uint32_t meshIndex = 0;
        const auto *last = value.data() + value.size();
        const auto parsed = std::from_chars(value.data(), last, meshIndex);
        if (!object.mesh || object.mesh->assetId == k_cubeMeshId || parsed.ec != std::errc{} || parsed.ptr != last)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.model_mesh_index"});
        }
        object.mesh->modelMeshIndex = meshIndex;
    }
    if (!a_values[7].empty())
        object.material = SceneMaterialDescriptor{std::string(a_values[7])};
    const std::span values(a_values);
    auto collider = read_collider(object, values.subspan<8, 6>());
    if (!collider.has_value())
    {
        return collider;
    }
    auto rigidBody = read_rigid_body(object, values.subspan<14, 3>());
    if (!rigidBody.has_value())
    {
        return rigidBody;
    }
    auto pointLight = read_point_light(object, values.subspan<17, 3>());
    if (!pointLight.has_value())
    {
        return pointLight;
    }
    auto directionalLight = read_directional_light(object, values.subspan<k_directionalLightField, 2>());
    if (!directionalLight.has_value())
    {
        return directionalLight;
    }
    auto audio = read_audio_source(object, values.subspan<20, 4>());
    if (!audio.has_value())
    {
        return audio;
    }
    for (const auto &script : a_scripts)
    {
        if (script.fields != 7)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_required_fields"});
        object.scripts.push_back(script.descriptor);
    }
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

/// @brief Parse と作成した設定を同じ正値条件で検証する
[[nodiscard]] bool valid_positive(float a_value) noexcept
{
    return std::isfinite(a_value) && a_value > 0.0f;
}

/// @brief Editor から与える色とファイルの色を同じ正規化範囲で検証する
[[nodiscard]] bool valid_light(math::float3 a_color, float a_intensity) noexcept
{
    return a_color.x >= 0.0f && a_color.x <= 1.0f && a_color.y >= 0.0f && a_color.y <= 1.0f &&
           a_color.z >= 0.0f && a_color.z <= 1.0f && std::isfinite(a_intensity) && a_intensity >= 0.0f;
}

/// @brief 全形状の編集値を保存可能に保ち、剛体単独の設定を拒否する
Result<void> validate_physics(const SceneObjectDescriptor &a_object)
{
    if (a_object.collider)
    {
        const auto &collider = *a_object.collider;
        if (static_cast<std::size_t>(collider.shape) >= k_colliderShapes.size() ||
            !valid_positive(collider.halfExtents.x) || !valid_positive(collider.halfExtents.y) ||
            !valid_positive(collider.halfExtents.z) || !valid_positive(collider.radius) ||
            !valid_positive(collider.halfHeight) || !std::isfinite(collider.offset.x) ||
            !std::isfinite(collider.offset.y) || !std::isfinite(collider.offset.z))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.collider"});
        }
    }
    if (a_object.rigidBody &&
        (!a_object.collider || static_cast<std::size_t>(a_object.rigidBody->motion) >= k_rigidBodyMotions.size() ||
         !valid_positive(a_object.rigidBody->mass)))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.rigid_body"});
    }
    return Result<void>::success();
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
    std::vector<bool> movingBranch(objects.size(), false);
    std::vector<std::size_t> path;
    for (std::size_t index = 0; index < objects.size(); ++index)
    {
        path.clear();
        auto node = std::optional{index};
        while (node && states[*node] == Visit::New)
        {
            states[*node] = Visit::Visiting;
            path.push_back(*node);
            node = parents[*node];
        }
        if (node && states[*node] == Visit::Visiting)
        {
            return parentResult::failure({ErrorCategory::InvalidArgument, "Scene.parent_cycle"});
        }
        bool hasMovingParent = node && movingBranch[*node];
        for (auto it = path.rbegin(); it != path.rend(); ++it)
        {
            const auto &object = objects[*it];
            // 子の形状を移動剛体に固定するには単一 Body の複合形状が必要になる
            if (hasMovingParent && object.collider)
            {
                return parentResult::failure({ErrorCategory::InvalidArgument, "Scene.physics.moving_parent"});
            }
            hasMovingParent = hasMovingParent ||
                              (object.rigidBody && object.rigidBody->motion != SceneRigidBodyMotion::Static);
            movingBranch[*it] = hasMovingParent;
            states[*it] = Visit::Complete;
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
        if ((a_descriptor.formatVersion < 1 || a_descriptor.formatVersion > k_directionalLightSceneVersion) ||
            !is_valid_uuid_text(a_descriptor.sceneId) || !valid_name(a_descriptor.name))
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.descriptor"});
        if (const auto &ambientLight = a_descriptor.ambientLight)
        {
            if (!valid_light(ambientLight->color, ambientLight->intensity))
            {
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.ambient_light"});
            }
            a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_lightingSceneVersion);
        }
        std::unordered_set<std::string_view> ids;
        for (auto &object : a_descriptor.objects)
        {
            if (!is_valid_uuid_text(object.objectId) || !valid_name(object.name) || !ids.insert(object.objectId).second)
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.object_identity"});
            if (object.prefabSourceId)
            {
                if (!is_valid_uuid_text(*object.prefabSourceId))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.prefab_source_id"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_prefabSourceSceneVersion);
            }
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
            if (object.mesh && object.mesh->modelMeshIndex)
            {
                if (object.mesh->assetId == k_cubeMeshId)
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.model_mesh_index"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_modelMeshSceneVersion);
            }
            if (object.material)
            {
                if (!object.mesh || !is_valid_asset_id(object.material->assetId))
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.material_asset"});
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, 3u);
            }
            if (!object.materialSlotOverrides.empty())
            {
                auto &slots = object.materialSlotOverrides;
                if (!object.mesh || slots.size() > k_maxModelMaterialSlots)
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.material_slots"});
                }
                std::ranges::sort(slots, {}, &SceneMaterialSlotOverride::slotId);
                std::string_view previous;
                for (const auto &slot : slots)
                {
                    if (!is_valid_model_material_slot_id(slot.slotId) ||
                        !is_valid_asset_id(slot.materialAssetId) || slot.slotId == previous)
                    {
                        return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.material_slot"});
                    }
                    previous = slot.slotId;
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_materialSlotSceneVersion);
            }
            auto physics = validate_physics(object);
            if (!physics.has_value())
            {
                return Result<Scene>::failure(*physics.try_error());
            }
            if (object.collider)
            {
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, 6u);
            }
            if (const auto &light = object.pointLight)
            {
                if (!valid_light(light->color, light->intensity) || !valid_positive(light->range))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.point_light"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_lightingSceneVersion);
            }
            if (const auto &light = object.directionalLight)
            {
                if (!valid_light(light->color, light->intensity))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.directional_light"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_directionalLightSceneVersion);
            }
            if (const auto &audio = object.audioSource)
            {
                if ((!audio->clipAssetId.empty() && !is_valid_uuid_text(audio->clipAssetId)) ||
                    !std::isfinite(audio->volume) || audio->volume < 0.0f || audio->volume > 1.0f)
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.audio_source"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_audioSceneVersion);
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
                    a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, 5u);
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
        std::array<std::string_view, k_ambientLightKeys.size()> ambientLight{};
        std::array<std::string_view, k_objectKeys.size()> object{};
        std::array<std::string_view, k_transformKeys.size()> transform{};
        std::vector<ParsedScript> scripts;
        std::vector<SceneMaterialSlotOverride> materialSlots;
        std::string_view objectId;
        std::string_view parentId;
        std::string_view prefabSourceId;
        bool hasScripts = false;
        bool hasParents = false;
        bool hasPrefabSource = false;
        bool hasMaterialSlots = false;
        const auto finish = [&]
        {
            auto finished = finish_object(descriptor, objectId, object, transform, scripts);
            if (finished.has_value() && !parentId.empty())
            {
                descriptor.objects.back().parentObjectId.emplace(parentId);
                hasParents = true;
                parentId = {};
            }
            if (finished.has_value() && !prefabSourceId.empty())
            {
                descriptor.objects.back().prefabSourceId.emplace(prefabSourceId);
                hasPrefabSource = true;
                prefabSourceId = {};
            }
            if (finished.has_value() && !materialSlots.empty())
            {
                descriptor.objects.back().materialSlotOverrides = std::move(materialSlots);
                materialSlots.clear();
                hasMaterialSlots = true;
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
            if (!objectId.empty() && key == "prefab.sourceId")
            {
                if (a_isPrefab || !prefabSourceId.empty() || !is_valid_uuid_text(value))
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.prefab_source_id"});
                }
                prefabSourceId = value;
                continue;
            }
            if (!objectId.empty() && key.starts_with("script."))
            {
                if (a_isPrefab && header[0] != "2" && header[0] != "3" && header[0] != k_pointLightPrefabVersion &&
                    header[0] != k_audioPrefabVersion && header[0] != k_materialSlotPrefabVersion &&
                    header[0] != k_modelMeshPrefabVersion && header[0] != k_directionalLightPrefabVersion)
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Prefab.script_component"});
                }
                auto stored = store_script(scripts, key, value);
                if (!stored.has_value())
                    return parseResult::failure(*stored.try_error());
                hasScripts = true;
                continue;
            }
            if (!objectId.empty() && key.starts_with(k_materialSlotKey))
            {
                const auto slotId = key.substr(k_materialSlotKey.size());
                if (materialSlots.size() >= k_maxModelMaterialSlots ||
                    !is_valid_model_material_slot_id(slotId) || !is_valid_asset_id(value))
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.material_slot"});
                }
                materialSlots.push_back({std::string(slotId), std::string(value)});
                continue;
            }
            if (objectId.empty() && !a_isPrefab && std::ranges::find(k_ambientLightKeys, key) != k_ambientLightKeys.end())
            {
                auto stored = store_value(k_ambientLightKeys, ambientLight, key, value);
                if (!stored.has_value())
                {
                    return parseResult::failure(*stored.try_error());
                }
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
        const bool hasPhysics = std::ranges::any_of(descriptor.objects, [](const SceneObjectDescriptor &a_object)
                                                     { return a_object.collider.has_value() || a_object.rigidBody.has_value(); });
        const bool hasPointLights = std::ranges::any_of(descriptor.objects, [](const SceneObjectDescriptor &a_object)
        {
            return a_object.pointLight.has_value();
        });
        const bool hasDirectionalLights = std::ranges::any_of(descriptor.objects,
            [](const SceneObjectDescriptor &a_object) { return a_object.directionalLight.has_value(); });
        const bool hasAudioSources = std::ranges::any_of(descriptor.objects, [](const SceneObjectDescriptor &a_object)
        {
            return a_object.audioSource.has_value();
        });
        const bool hasModelMeshIndices = std::ranges::any_of(descriptor.objects,
            [](const SceneObjectDescriptor &a_object) { return a_object.mesh && a_object.mesh->modelMeshIndex; });
        if (a_isPrefab)
        {
            const bool supportsDirectionalLights = header[0] == k_directionalLightPrefabVersion;
            const bool supportsModelMeshIndices = supportsDirectionalLights || header[0] == k_modelMeshPrefabVersion;
            const bool supportsMaterialSlots = supportsModelMeshIndices || header[0] == k_materialSlotPrefabVersion;
            const bool supportsAudio = supportsMaterialSlots || header[0] == k_audioPrefabVersion;
            const bool supportsPointLights = supportsAudio || header[0] == k_pointLightPrefabVersion;
            if ((!supportsPointLights && header[0] != "1" && header[0] != "2" && header[0] != "3") ||
                descriptor.objects.empty() || (header[0] != "3" && !supportsPointLights && hasPhysics) ||
                (hasPointLights && !supportsPointLights) || (hasAudioSources && !supportsAudio) ||
                (hasMaterialSlots && !supportsMaterialSlots) || (hasModelMeshIndices && !supportsModelMeshIndices) ||
                (hasDirectionalLights && !supportsDirectionalLights))
            {
                return parseResult::failure({ErrorCategory::InvalidArgument, "Prefab.descriptor"});
            }
            descriptor.formatVersion = header[0] == "3" ? 6u : header[0] == "2" ? 5u : hasMaterials ? 3u : 1u;
            if (supportsPointLights)
            {
                descriptor.formatVersion = supportsDirectionalLights ? k_directionalLightSceneVersion
                    : supportsModelMeshIndices ? k_modelMeshSceneVersion
                    : supportsMaterialSlots ? k_materialSlotSceneVersion
                    : supportsAudio ? k_audioSceneVersion : k_lightingSceneVersion;
            }
        }
        else
        {
            auto readAmbientLight = read_ambient_light(descriptor, ambientLight);
            if (!readAmbientLight.has_value())
            {
                return parseResult::failure(*readAmbientLight.try_error());
            }
            const bool hasExtended = std::ranges::any_of(descriptor.objects, [](const SceneObjectDescriptor &a_object)
            {
                return std::ranges::any_of(a_object.scripts, has_extended_properties);
            });
            std::uint32_t version = 0;
            const auto *last = header[0].data() + header[0].size();
            const auto parsed = std::from_chars(header[0].data(), last, version);
            if (parsed.ec != std::errc{} || parsed.ptr != last || header[0].front() == '0' ||
                version < 1 || version > k_directionalLightSceneVersion)
            {
                return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.formatVersion"});
            }
            if ((version < 2 && hasScripts) || (version < 3 && hasMaterials) || (version < 4 && hasParents) ||
                (version < 5 && hasExtended) || (version < 6 && hasPhysics) ||
                (version < k_prefabSourceSceneVersion && hasPrefabSource) ||
                (version < k_lightingSceneVersion && (hasPointLights || descriptor.ambientLight)) ||
                (version < k_audioSceneVersion && hasAudioSources) ||
                (version < k_materialSlotSceneVersion && hasMaterialSlots) ||
                (version < k_modelMeshSceneVersion && hasModelMeshIndices) ||
                (version < k_directionalLightSceneVersion && hasDirectionalLights))
            {
                return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.formatVersion"});
            }
            descriptor.formatVersion = version;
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
    return create(parsed.take_value());
}

Result<Prefab> Prefab::create(SceneDescriptor a_descriptor)
{
    if (a_descriptor.objects.empty() || a_descriptor.ambientLight)
    {
        return Result<Prefab>::failure({ErrorCategory::InvalidArgument, "Prefab.descriptor"});
    }
    // 新しく保存する Prefab は展開済みの Object 定義から独立した原本を作る
    for (auto &object : a_descriptor.objects)
    {
        object.prefabSourceId.reset();
    }
    auto scene = Scene::create(std::move(a_descriptor));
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

Result<Prefab> Prefab::load(IFileSystem &a_files, const Path &a_file)
{
    try
    {
        auto file = a_files.absolute_path(a_file);
        if (!file.has_value())
        {
            return Result<Prefab>::failure(*file.try_error());
        }
        if (!file.try_value()->is_absolute() || file.try_value()->extension() != ".cueprefab")
        {
            return Result<Prefab>::failure({ErrorCategory::InvalidArgument, "Prefab.extension"});
        }
        auto bytes = a_files.read_all(*file.try_value(), Scene::k_maxFileBytes);
        if (!bytes.has_value())
        {
            return Result<Prefab>::failure(*bytes.try_error());
        }
        const auto &data = *bytes.try_value();
        return parse(std::string_view(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size()));
    }
    catch (const std::bad_alloc &)
    {
        return Result<Prefab>::failure({ErrorCategory::PlatformFailure, "Prefab.load.allocation"});
    }
}

Result<std::string> Prefab::serialize() const
{
    return m_objects.serialize_objects(true);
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
    std::unordered_set<std::string_view> audioClips;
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
        for (const auto &slot : object.materialSlotOverrides)
        {
            materials.insert(slot.materialAssetId);
        }
        if (object.audioSource && !object.audioSource->clipAssetId.empty())
        {
            audioClips.insert(object.audioSource->clipAssetId);
        }
    }
    for (const auto &dependency : a_dependencies)
    {
        bool matches = false;
        switch (dependency.kind())
        {
        case AssetKind::Model:
            matches = models.erase(dependency.text()) == 1;
            break;
        case AssetKind::Material:
            matches = materials.erase(dependency.text()) == 1;
            break;
        case AssetKind::Audio:
            matches = audioClips.erase(dependency.text()) == 1;
            break;
        default:
            break;
        }
        if (!matches)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                                          std::string(a_kind) + ".pack_dependency:" + dependency.text()});
        }
    }
    if (!models.empty() || !materials.empty() || !audioClips.empty())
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
    return serialize_objects(false);
}

Result<std::string> Scene::serialize_objects(bool a_isPrefab) const
{
    try
    {
        std::string text;
        if (a_isPrefab)
        {
            const bool hasModelMeshIndices = std::ranges::any_of(m_descriptor.objects,
                [](const SceneObjectDescriptor &a_object) { return a_object.mesh && a_object.mesh->modelMeshIndex; });
            const bool hasMaterialSlots = std::ranges::any_of(m_descriptor.objects,
                [](const SceneObjectDescriptor &a_object) { return !a_object.materialSlotOverrides.empty(); });
            const bool hasAudioSources = std::ranges::any_of(m_descriptor.objects, [](const SceneObjectDescriptor &a_object)
            {
                return a_object.audioSource.has_value();
            });
            const bool hasPointLights = std::ranges::any_of(m_descriptor.objects, [](const SceneObjectDescriptor &a_object)
            {
                return a_object.pointLight.has_value();
            });
            const bool hasDirectionalLights = std::ranges::any_of(m_descriptor.objects,
                [](const SceneObjectDescriptor &a_object) { return a_object.directionalLight.has_value(); });
            text = "prefabVersion=";
            text += hasDirectionalLights ? k_directionalLightPrefabVersion
                : hasModelMeshIndices ? k_modelMeshPrefabVersion : hasMaterialSlots ? k_materialSlotPrefabVersion
                : hasAudioSources ? k_audioPrefabVersion : hasPointLights ? k_pointLightPrefabVersion
                                                                         : std::string_view{"3"};
            text += "\nprefabId=";
        }
        else
        {
            text = "formatVersion=" + std::to_string(m_descriptor.formatVersion) + "\nsceneId=";
        }
        text += m_descriptor.sceneId + "\nname=" + m_descriptor.name + "\n";
        if (const auto &light = m_descriptor.ambientLight)
        {
            append_values(text, k_ambientLightKeys[0], light->color.x, light->color.y, light->color.z);
            append_values(text, k_ambientLightKeys[1], light->intensity);
        }
        for (const auto &object : m_descriptor.objects)
        {
            text += "\n[object " + object.objectId + "]\nname=" + object.name +
                    "\nactive=" + (object.isActive ? "true\n" : "false\n");
            if (object.parentObjectId)
            {
                text += "parent=" + *object.parentObjectId + '\n';
            }
            if (object.prefabSourceId)
            {
                text += "prefab.sourceId=" + *object.prefabSourceId + '\n';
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
            {
                text += "mesh.assetId=" + object.mesh->assetId + '\n';
                if (object.mesh->modelMeshIndex)
                {
                    text += "mesh.modelMeshIndex=" + std::to_string(*object.mesh->modelMeshIndex) + '\n';
                }
            }
            if (object.material)
                text += "material.assetId=" + object.material->assetId + '\n';
            for (const auto &slot : object.materialSlotOverrides)
            {
                text += k_materialSlotKey;
                text += slot.slotId + '=' + slot.materialAssetId + '\n';
            }
            if (const auto &collider = object.collider)
            {
                text += "collider.shape=";
                text += k_colliderShapes[static_cast<std::size_t>(collider->shape)];
                text += '\n';
                append_values(text, "collider.halfExtents", collider->halfExtents.x, collider->halfExtents.y,
                              collider->halfExtents.z);
                append_values(text, "collider.offset", collider->offset.x, collider->offset.y, collider->offset.z);
                append_values(text, "collider.radius", collider->radius);
                append_values(text, "collider.halfHeight", collider->halfHeight);
                text += collider->isTrigger ? "collider.isTrigger=true\n" : "collider.isTrigger=false\n";
            }
            if (const auto &rigidBody = object.rigidBody)
            {
                text += "rigidBody.motion=";
                text += k_rigidBodyMotions[static_cast<std::size_t>(rigidBody->motion)];
                text += '\n';
                append_values(text, "rigidBody.mass", rigidBody->mass);
                text += rigidBody->useGravity ? "rigidBody.useGravity=true\n" : "rigidBody.useGravity=false\n";
            }
            if (const auto &light = object.pointLight)
            {
                append_values(text, "pointLight.color", light->color.x, light->color.y, light->color.z);
                append_values(text, "pointLight.intensity", light->intensity);
                append_values(text, "pointLight.range", light->range);
            }
            if (const auto &light = object.directionalLight)
            {
                append_values(text, "directionalLight.color", light->color.x, light->color.y, light->color.z);
                append_values(text, "directionalLight.intensity", light->intensity);
            }
            if (const auto &audio = object.audioSource)
            {
                if (!audio->clipAssetId.empty())
                {
                    text += "audio.clipAssetId=" + audio->clipAssetId + '\n';
                }
                append_values(text, "audio.volume", audio->volume);
                text += audio->playOnStart ? "audio.playOnStart=true\n" : "audio.playOnStart=false\n";
                text += audio->isLooping ? "audio.loop=true\n" : "audio.loop=false\n";
            }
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
            if (text.size() > k_maxFileBytes)
            {
                return Result<std::string>::failure({ErrorCategory::InvalidArgument, "Scene.serialize.size"});
            }
        }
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

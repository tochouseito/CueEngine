#include <Scene/Scene.h>

#include "PrefabLinkFormat.h"
#include "TimelineFormat.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <memory>
#include <new>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Assets/AssetPack.h>
#include <Assets/ColliderGeometry.h>
#include <Assets/ModelAsset.h>
#include <Assets/ResourceManager.h>
#include <Foundation/TextParser.h>
#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>
#include <Math/Projection.h>
#include <Math/Scalar.h>
#include <Math/VectorOperations.h>
#include <Platform/FileSystem.h>
#include <Scene/AnimationControllerFormat.h>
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
constexpr std::uint32_t k_directionalShadowSceneVersion = 13;
constexpr std::uint32_t k_spotLightSceneVersion = 14;
constexpr std::uint32_t k_spotShadowSceneVersion = 15;
constexpr std::uint32_t k_pointShadowSceneVersion = 16;
constexpr std::uint32_t k_effectSceneVersion = 17;
constexpr std::uint32_t k_skyboxSceneVersion = 18;
constexpr std::uint32_t k_diffuseIblSceneVersion = 19;
constexpr std::uint32_t k_specularIblSceneVersion = 20;
constexpr std::uint32_t k_objectComponentsSceneVersion = 21;
constexpr std::uint32_t k_animationPhysicsSceneVersion = 22;
constexpr std::uint32_t k_decalSceneVersion = 23;
constexpr std::uint32_t k_m26SceneVersion = 24;
constexpr std::uint32_t k_controllerSceneVersion = 25;
constexpr std::uint32_t k_navigationSceneVersion = 26;
constexpr std::uint32_t k_splineSceneVersion = 27;
constexpr std::uint32_t k_timelineSceneVersion = 28;
constexpr std::uint32_t k_prefabLinkSceneVersion = 29;
constexpr std::uint32_t k_prefabBaselineSceneVersion = 30;
constexpr std::size_t k_maxBakeText = 4 * 1024 * 1024;
constexpr std::uint8_t k_maxColliderLayer = 31;
constexpr std::string_view k_pointLightPrefabVersion = "4";
constexpr std::string_view k_audioPrefabVersion = "5";
constexpr std::string_view k_materialSlotPrefabVersion = "6";
constexpr std::string_view k_modelMeshPrefabVersion = "7";
constexpr std::string_view k_directionalLightPrefabVersion = "8";
constexpr std::string_view k_directionalShadowPrefabVersion = "9";
constexpr std::string_view k_spotLightPrefabVersion = "10";
constexpr std::string_view k_spotShadowPrefabVersion = "11";
constexpr std::string_view k_pointShadowPrefabVersion = "12";
constexpr std::string_view k_effectPrefabVersion = "13";
constexpr std::string_view k_objectComponentsPrefabVersion = "14";
constexpr std::string_view k_animationPhysicsPrefabVersion = "15";
constexpr std::string_view k_decalPrefabVersion = "16";
constexpr std::string_view k_m26PrefabVersion = "17";
constexpr std::string_view k_controllerPrefabVersion = "18";
constexpr std::string_view k_navigationPrefabVersion = "19";
constexpr std::string_view k_splinePrefabVersion = "20";
constexpr std::string_view k_nestedPrefabVersion = "21";
constexpr std::string_view k_variantPrefabVersion = "22";
constexpr std::string_view k_directionalShadowKey = "directionalLight.castsShadow";
constexpr std::string_view k_spotShadowKey = "spotLight.castsShadow";
constexpr std::string_view k_pointShadowKey = "pointLight.castsShadow";
constexpr std::string_view k_materialSlotKey = "material.slot.";
constexpr std::array<std::string_view, 3> k_sceneKeys{"formatVersion", "sceneId", "name"};
constexpr std::array<std::string_view, 3> k_prefabKeys{"prefabVersion", "prefabId", "name"};
constexpr std::array<std::string_view, 2> k_ambientLightKeys{"ambientLight.color", "ambientLight.intensity"};
constexpr std::array<std::string_view, 9> k_skyboxKeys{
    "skybox.textureAssetId", "skybox.rotationRadians", "skybox.intensity", "skybox.diffuseIbl",
    "skybox.diffuseIblIntensity", "skybox.diffuseIblCoefficients", "skybox.specularIbl", "skybox.specularIblIntensity",
    "skybox.specularIblCooked"};
constexpr std::size_t k_modelMeshIndexField = 24;
constexpr std::size_t k_directionalLightField = k_modelMeshIndexField + 1;
constexpr std::size_t k_spotLightField = k_directionalLightField + 3;
constexpr std::size_t k_pointShadowField = k_spotLightField + 6;
constexpr std::size_t k_effectAssetField = k_pointShadowField + 1;
constexpr std::size_t k_effectAutoplayField = k_effectAssetField + 1;
constexpr std::size_t k_meshAnimationField = k_effectAutoplayField + 1;
constexpr std::size_t k_lineRendererField = k_meshAnimationField + 1;
constexpr std::size_t k_gameUiField = k_lineRendererField + 1;
constexpr std::size_t k_locomotionField = k_gameUiField + 3;
constexpr std::size_t k_colliderLayerField = k_locomotionField + 1;
constexpr std::size_t k_decalField = k_colliderLayerField + 1;
constexpr std::size_t k_navigationField = k_decalField + 1;
constexpr std::size_t k_audioSettingsField = k_navigationField + 1;
constexpr std::size_t k_continuousField = k_audioSettingsField + 1;
constexpr std::size_t k_triggerLayersField = k_continuousField + 1;
constexpr std::size_t k_controllerIdField = k_triggerLayersField + 1;
constexpr std::size_t k_controllerField = k_controllerIdField + 1;
constexpr std::size_t k_navigationOptionsField = k_controllerField + 1;
constexpr std::size_t k_splineField = k_navigationOptionsField + 1;
constexpr std::size_t k_splineMotionField = k_splineField + 1;
constexpr std::size_t k_cameraRailField = k_splineMotionField + 1;
constexpr std::array<std::string_view, k_cameraRailField + 1> k_objectKeys{
    "name", "active", "camera.projection", "camera.fovYRadians", "camera.near", "camera.far",
    "mesh.assetId", "material.assetId", "collider.shape", "collider.halfExtents", "collider.offset",
    "collider.radius", "collider.halfHeight", "collider.isTrigger", "rigidBody.motion", "rigidBody.mass",
    "rigidBody.useGravity", "pointLight.color", "pointLight.intensity", "pointLight.range",
    "audio.clipAssetId", "audio.volume", "audio.playOnStart", "audio.loop", "mesh.modelMeshIndex",
    "directionalLight.color", "directionalLight.intensity", k_directionalShadowKey,
    "spotLight.color", "spotLight.intensity", "spotLight.range", "spotLight.innerAngleDegrees",
    "spotLight.outerAngleDegrees", k_spotShadowKey, k_pointShadowKey, "effect.assetId", "effect.playOnStart",
    "mesh.animation", "line.renderer", "ui.element", "ui.text", "ui.textureAssetId", "mesh.locomotion", "collider.layer",
    "material.decal", "navigation.settings", "audio.settings", "collider.continuousTrigger", "collider.triggerLayers",
    "mesh.controllerId", "mesh.controller", "navigation.options", "spline.path", "spline.motion", "camera.rail"};

/// @brief 配置された全 Object のうち一つでも経路があれば新形式を要求する
[[nodiscard]] bool has_spline(const SceneObjectDescriptor &a_object) noexcept
{
    return a_object.spline.has_value() || (a_object.camera && a_object.camera->rail);
}
constexpr std::array<std::string_view, 5> k_colliderShapes{"box", "sphere", "capsule", "mesh", "box2d"};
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

/// @brief 既存の箱だけの設定は旧形式のまま保存し、新しい意味を持つ項目だけ拡張する
[[nodiscard]] bool has_navigation_options(const SceneObjectDescriptor &a_object) noexcept
{
    const auto &nav = a_object.navigation;
    return nav && (nav->role == NavigationRole::Link || nav->source != NavigationSource::Box ||
                   nav->connectionGroup != 0 || nav->linkKind != NavigationLinkKind::Jump ||
                   !nav->bidirectional || !nav->isEnabled);
}

/// @brief 新しい Component の保存形式を Scene と Prefab で同じ条件で要求する
[[nodiscard]] bool uses_extended_object_components(const SceneObjectDescriptor &a_object) noexcept
{
    return a_object.gameUi || a_object.line || (a_object.mesh && a_object.mesh->animation) || (a_object.collider &&
        (a_object.collider->shape == SceneColliderShape::Mesh || a_object.collider->shape == SceneColliderShape::Box2D));
}

/// @brief Scene と Prefab の新規設定をまとめて判定する
[[nodiscard]] bool uses_m26_fields(const SceneObjectDescriptor &a_object) noexcept
{
    return (a_object.collider && (a_object.collider->continuousTrigger ||
                                  a_object.collider->triggerLayers != ~std::uint32_t{0})) ||
           a_object.navigation.has_value() ||
           (a_object.mesh && a_object.mesh->locomotion && a_object.mesh->locomotion->uses_graph_settings()) ||
           (a_object.audioSource && a_object.audioSource->settings != AudioSourceSettings{});
}

/// @brief 移動アニメーション・Layer が必要な場合にだけ保存形式を進める
[[nodiscard]] bool uses_animation_physics_fields(const SceneObjectDescriptor &a_object) noexcept
{
    return (a_object.mesh && (a_object.mesh->locomotion ||
            (a_object.mesh->animation && a_object.mesh->animation->rig))) ||
           (a_object.collider && a_object.collider->layer != 0);
}

/// @brief 一つの Script の必須項目を追跡し、不完全・重複項目を既定値で補完しない
struct ParsedScript final
{
    ScriptDescriptor descriptor;
    unsigned fields = 0;
};

/// @brief 行の Trim と衝突しない書式から Script の値を読む。未知の型 Tag を拒否する
bool read_script_property(ScriptPropertyValue &a_property, std::string_view a_value)
{
    const auto separator = a_value.find(':');
    const auto type = std::ranges::find(k_scriptPropertyFormats, a_value.substr(0, separator),
                                        &ScriptPropertyFormat::tag);
    if (separator == std::string_view::npos || type == k_scriptPropertyFormats.end())
    {
        return false;
    }
    a_property.kind = type->kind;
    a_value.remove_prefix(separator + 1);
    if (type->valueKind == PropertyValueKind::Number)
    {
        return text::parse_number(a_value, a_property.number);
    }
    if (type->valueKind == PropertyValueKind::Boolean)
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
            if (!text::parse_number(axis, a_property.vector[index]) ||
                ((comma == std::string_view::npos) != (index + 1 == count)))
            {
                return false;
            }
            a_value.remove_prefix(axis.size() + (comma != std::string_view::npos));
        }
        return true;
    }
    if (type->valueKind == PropertyValueKind::String)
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
        if (!text::parse_number(a_value, script.schemaVersion))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.script_schema"});
        }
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

/// @brief File と所有 Descriptor で同じ表示名の制約を使う
bool valid_name(std::string_view a_name, std::size_t a_maxBytes = 256) noexcept
{
    return !a_name.empty() && a_name.size() <= a_maxBytes && text::trim(a_name) == a_name && is_valid_utf8_text(a_name) &&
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
        const auto part = text::trim(a_text.substr(0, comma));
        if (!text::parse_number(part, values[index]) || !std::isfinite(values[index]))
        {
            return Result<std::array<float, Count>>::failure({ErrorCategory::InvalidArgument, "Scene.numeric_value"});
        }
        if (comma != std::string_view::npos)
            a_text.remove_prefix(comma + 1);
    }
    return Result<std::array<float, Count>>::success(values);
}

// 列挙型の整数値を保存形式にせず、区間の始点に補間方法を記録する
constexpr std::array<std::string_view, 3> k_splineModes{"linear", "hermite", "bezier"};

/// @brief open または closed に続く各制御点の補間方法・位置・入出力接線を順番に復元する
[[nodiscard]] Result<SceneSplineDescriptor> read_spline(std::string_view a_data)
{
    using parsed = Result<SceneSplineDescriptor>;
    const auto split = a_data.find('|');
    const auto kind = a_data.substr(0, split);
    if (split == std::string_view::npos || (kind != "open" && kind != "closed"))
    {
        return parsed::failure({ErrorCategory::InvalidArgument, "Scene.spline.kind"});
    }
    SceneSplineDescriptor spline;
    spline.isClosed = kind == "closed";
    a_data.remove_prefix(split + 1);
    while (true)
    {
        const auto next = a_data.find('|');
        const auto point = a_data.substr(0, next);
        const auto comma = point.find(',');
        const auto mode = std::ranges::find(k_splineModes, point.substr(0, comma));
        if (comma == std::string_view::npos || mode == k_splineModes.end())
        {
            return parsed::failure({ErrorCategory::InvalidArgument, "Scene.spline.mode"});
        }
        const auto numbers = parse_numbers<9>(point.substr(comma + 1));
        if (!numbers.has_value())
        {
            return parsed::failure({ErrorCategory::InvalidArgument, "Scene.spline.point"});
        }
        const auto &v = *numbers.try_value();
        spline.points.push_back({{v[0], v[1], v[2]}, {v[3], v[4], v[5]}, {v[6], v[7], v[8]},
                                 static_cast<math::SplineInterpolation>(mode - k_splineModes.begin())});
        if (next == std::string_view::npos)
        {
            return parsed::success(std::move(spline));
        }
        a_data.remove_prefix(next + 1);
    }
}

/// @brief 制御点と速度は同じ順序で復元する。名前にはコンマも使えるため距離との境界だけを分割する
[[nodiscard]] bool read_spline_motion(std::string_view a_text, SceneSplineDescriptor &a_path)
{
    auto divider = a_text.find('|');
    auto speeds = a_text.substr(0, divider);
    const auto mode = speeds.substr(0, speeds.find(','));
    if (mode != "loop" && mode != "once")
    {
        return false;
    }
    a_path.motion.loop = mode == "loop";
    speeds.remove_prefix(mode.size());
    for (auto &point : a_path.points)
    {
        if (!speeds.starts_with(','))
        {
            return false;
        }
        speeds.remove_prefix(1);
        const auto speed = speeds.substr(0, speeds.find(','));
        if (!text::parse_number(speed, point.speed))
        {
            return false;
        }
        speeds.remove_prefix(speed.size());
    }
    while (divider != std::string_view::npos)
    {
        a_text.remove_prefix(divider + 1);
        divider = a_text.find('|');
        const auto entry = a_text.substr(0, divider);
        const auto comma = entry.find(',');
        float distance{};
        if (comma == std::string_view::npos || !text::parse_number(entry.substr(0, comma), distance))
        {
            return false;
        }
        a_path.motion.markers.push_back({std::string(entry.substr(comma + 1)), distance});
    }
    return speeds.empty();
}

/// @brief 既存の再生 7 項目の後ろに、Layer ごとの設定と元の Joint 順の Mask を任意で付ける
[[nodiscard]] bool parse_animation_layers(std::string_view a_tail, AnimationPlayback &a_playback)
{
    auto layers = std::make_shared<AnimationLayers>();
    while (!a_tail.empty())
    {
        a_tail.remove_prefix(1);
        const auto separator = a_tail.find(';');
        const auto entry = a_tail.substr(0, separator);
        const auto colon = entry.find(':');
        const auto config = entry.substr(0, colon);
        const auto trigger = config.find('/');
        const auto fields = parse_numbers<7>(config.substr(0, trigger));
        if (!fields.has_value() || layers->size() >= k_maxAnimationLayers)
        {
            return false;
        }
        const auto &[clip, start, speed, weight, looping, additive, fade] = *fields.try_value();
        if (clip < 0.0f || clip > (std::numeric_limits<std::uint16_t>::max)() || std::trunc(clip) != clip ||
            (looping != 0.0f && looping != 1.0f) || (additive != 0.0f && additive != 1.0f))
        {
            return false;
        }
        auto &layer = layers->emplace_back();
        layer.clip = static_cast<std::uint16_t>(clip);
        layer.startSeconds = start;
        layer.speed = speed;
        layer.weight = weight;
        layer.isLooping = looping != 0.0f;
        layer.isAdditive = additive != 0.0f;
        layer.fadeSeconds = fade;
        if (trigger != std::string_view::npos)
        {
            const auto settings = parse_numbers<2>(config.substr(trigger + 1));
            if (!settings.has_value())
            {
                return false;
            }
            const auto &[priority, canInterrupt] = *settings.try_value();
            if (priority < 0.0f || priority > (std::numeric_limits<std::uint16_t>::max)() ||
                std::trunc(priority) != priority || (canInterrupt != 0.0f && canInterrupt != 1.0f))
            {
                return false;
            }
            layer.priority = static_cast<std::uint16_t>(priority);
            layer.canInterrupt = canInterrupt != 0.0f;
            layer.isTriggered = true;
        }
        if (colon != std::string_view::npos)
        {
            auto mask = entry.substr(colon + 1);
            while (true)
            {
                float value = 0.0f;
                const auto comma = mask.find(',');
                if (layer.mask.size() >= k_maxAnimationMaskJoints ||
                    !text::parse_number(mask.substr(0, comma), value))
                {
                    return false;
                }
                layer.mask.push_back(value);
                if (comma == std::string_view::npos)
                {
                    break;
                }
                mask.remove_prefix(comma + 1);
            }
        }
        if (!is_valid_animation_layer(layer))
        {
            return false;
        }
        if (separator == std::string_view::npos)
        {
            break;
        }
        a_tail.remove_prefix(separator);
    }
    a_playback.layers = std::move(layers);
    return true;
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

/// @brief SkyBox を指定する Scene は参照 ID と表示設定を一組で保存する
Result<void> read_skybox(SceneDescriptor &a_scene, std::span<const std::string_view, k_skyboxKeys.size()> a_values)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty))
    {
        return Result<void>::success();
    }
    const auto rotation = parse_numbers<1>(a_values[1]);
    const auto intensity = parse_numbers<1>(a_values[2]);
    if (!is_valid_asset_id(a_values[0]) || !rotation.has_value() || !intensity.has_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.skybox_fields"});
    }
    auto &skybox = a_scene.skybox.emplace();
    skybox.textureAssetId = a_values[0];
    skybox.rotationRadians = rotation.try_value()->front();
    skybox.intensity = intensity.try_value()->front();
    if (!a_values[3].empty() || !a_values[4].empty() || !a_values[5].empty())
    {
        const auto diffuseIntensity = parse_numbers<1>(a_values[4]);
        if ((a_values[3] != "true" && a_values[3] != "false") || !diffuseIntensity.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.diffuse_ibl_fields"});
        }
        skybox.isDiffuseIblEnabled = a_values[3] == "true";
        skybox.diffuseIblIntensity = diffuseIntensity.try_value()->front();
        if (!a_values[5].empty())
        {
            const auto rgb = parse_numbers<diffuseIblCoefficients{}.size() * 3>(a_values[5]);
            if (!skybox.isDiffuseIblEnabled || !rgb.has_value())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.diffuse_ibl_coefficients"});
            }
            const auto &values = *rgb.try_value();
            auto &coefficients = skybox.cookedDiffuseIbl.emplace();
            for (std::size_t index = 0; index < coefficients.size(); ++index)
            {
                coefficients[index] = {values[index * 3], values[index * 3 + 1], values[index * 3 + 2]};
            }
        }
    }
    if (!a_values[6].empty() || !a_values[7].empty())
    {
        const auto specularIntensity = parse_numbers<1>(a_values[7]);
        if ((a_values[6] != "true" && a_values[6] != "false") || !specularIntensity.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.specular_ibl_fields"});
        }
        skybox.isSpecularIblEnabled = a_values[6] == "true";
        skybox.specularIblIntensity = specularIntensity.try_value()->front();
    }
    if (!a_values[8].empty() && a_values[8] != "true")
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.specular_ibl_cooked_field"});
    }
    skybox.hasCookedSpecularIbl = a_values[8] == "true";
    return Result<void>::success();
}

/// @brief 点光源の保存項目を読み、旧版で省略された影設定を無効にする
Result<void> read_point_light(SceneObjectDescriptor &a_object, std::span<const std::string_view, 3> a_values,
                              std::string_view a_shadow)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty) && a_shadow.empty())
    {
        return Result<void>::success();
    }
    const auto color = parse_numbers<3>(a_values[0]);
    const auto intensity = parse_numbers<1>(a_values[1]);
    const auto range = parse_numbers<1>(a_values[2]);
    if (!color.has_value() || !intensity.has_value() || !range.has_value() ||
        (!a_shadow.empty() && a_shadow != "true" && a_shadow != "false"))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.point_light_fields"});
    }
    const auto &rgb = *color.try_value();
    a_object.pointLight = ScenePointLightDescriptor{
        {rgb[0], rgb[1], rgb[2]}, intensity.try_value()->front(), range.try_value()->front(), a_shadow == "true"};
    return Result<void>::success();
}

/// @brief 平行光源の色と強度を読み、旧版で省略された影設定を無効にする
Result<void> read_directional_light(SceneObjectDescriptor &a_object, std::span<const std::string_view, 3> a_values)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty))
    {
        return Result<void>::success();
    }
    const auto color = parse_numbers<3>(a_values[0]);
    const auto intensity = parse_numbers<1>(a_values[1]);
    if (!color.has_value() || !intensity.has_value() ||
        (!a_values[2].empty() && a_values[2] != "true" && a_values[2] != "false"))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.directional_light_fields"});
    }
    const auto &rgb = *color.try_value();
    a_object.directionalLight = SceneDirectionalLightDescriptor{
        {rgb[0], rgb[1], rgb[2]}, intensity.try_value()->front(), a_values[2] == "true"};
    return Result<void>::success();
}

/// @brief 円錐と光量の全項目を読み、旧版で省略された影設定を無効にする
Result<void> read_spot_light(SceneObjectDescriptor &a_object, std::span<const std::string_view, 6> a_values)
{
    if (std::ranges::all_of(a_values, &std::string_view::empty))
    {
        return Result<void>::success();
    }
    const auto color = parse_numbers<3>(a_values[0]);
    const auto intensity = parse_numbers<1>(a_values[1]);
    const auto range = parse_numbers<1>(a_values[2]);
    const auto innerAngle = parse_numbers<1>(a_values[3]);
    const auto outerAngle = parse_numbers<1>(a_values[4]);
    if (!color.has_value() || !intensity.has_value() || !range.has_value() || !innerAngle.has_value() ||
        !outerAngle.has_value() || (!a_values[5].empty() && a_values[5] != "true" && a_values[5] != "false"))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.spot_light_fields"});
    }
    const auto &rgb = *color.try_value();
    a_object.spotLight = SceneSpotLightDescriptor{{rgb[0], rgb[1], rgb[2]}, intensity.try_value()->front(),
        range.try_value()->front(), innerAngle.try_value()->front(), outerAngle.try_value()->front(),
        a_values[5] == "true"};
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
    if (const auto field = a_values[k_cameraRailField]; !field.empty())
    {
        // 注視対象の空欄も区切りで保持し、旧 Camera は経路を持たないまま読み込む
        const auto first = field.find('|');
        const auto second = field.find('|', first + 1);
        const auto third = field.find('|', second + 1);
        if (!object.camera || first == field.npos || second == field.npos || third == field.npos)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.camera_rail"});
        }
        const auto mode = field.substr(second + 1, third - second - 1);
        auto values = parse_numbers<6>(field.substr(third + 1));
        if (!values.has_value() || (mode != "fixed" && mode != "tangent"))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.camera_rail_settings"});
        }
        const auto &v = *values.try_value();
        object.camera->rail = SceneCameraRail{std::string(field.substr(0, first)),
                                              std::string(field.substr(first + 1, second - first - 1)),
                                              {v[0], v[1], {v[2], v[3], v[4]}, mode == "tangent", v[5]}};
    }
    if (!a_values[6].empty())
        object.mesh = SceneMeshDescriptor{std::string(a_values[6])};
    if (const auto value = a_values[k_modelMeshIndexField]; !value.empty())
    {
        std::uint32_t meshIndex = 0;
        if (!object.mesh || is_builtin_mesh_id(object.mesh->assetId) || !text::parse_number(value, meshIndex))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.model_mesh_index"});
        }
        object.mesh->modelMeshIndex = meshIndex;
    }
    if (const auto field = a_values[k_meshAnimationField]; !field.empty())
    {
        const auto rigAt = field.find('@');
        const auto playback = field.substr(0, rigAt);
        const auto events = playback.find('|');
        const auto value = playback.substr(0, events);
        const auto separator = value.find(';');
        const auto fields = parse_numbers<7>(value.substr(0, separator));
        if (!object.mesh || !fields.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_animation"});
        }
        const auto &[clip, start, speed, playing, looping, from, transition] = *fields.try_value();
        constexpr float k_maxClip = static_cast<float>((std::numeric_limits<std::uint16_t>::max)());
        if (clip < 0.0f || clip > k_maxClip || std::trunc(clip) != clip ||
            from < -1.0f || from > k_maxClip || std::trunc(from) != from ||
            (playing != 0.0f && playing != 1.0f) || (looping != 0.0f && looping != 1.0f))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_animation_fields"});
        }
        object.mesh->animation = AnimationPlayback{static_cast<std::uint16_t>(clip), start, speed, playing != 0.0f,
            looping != 0.0f, from < 0.0f ? std::nullopt : std::optional{static_cast<std::uint16_t>(from)}, transition};
        if (separator != std::string_view::npos && !parse_animation_layers(value.substr(separator), *object.mesh->animation))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_animation_layer"});
        }
        // 通知は描画に使わないため Layer と分け、同時刻の記述順を維持する
        if (rigAt != std::string_view::npos)
        {
            const auto rigValues = parse_numbers<7>(field.substr(rigAt + 1));
            if (!rigValues.has_value())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.animation_rig"});
            }
            const auto &[root, left, right, step, sole, fade, slope] = *rigValues.try_value();
            const auto validJoint = [](float a_joint)
            {
                return a_joint >= -1.0f && a_joint < static_cast<float>(k_maxAnimationMaskJoints) &&
                       std::trunc(a_joint) == a_joint;
            };
            if (!validJoint(root) || !validJoint(left) || !validJoint(right) || (left < 0.0f) != (right < 0.0f))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.animation_rig_joint"});
            }
            auto rig = std::make_shared<AnimationRig>();
            if (root >= 0.0f)
            {
                rig->rootMotion = static_cast<std::uint16_t>(root);
            }
            if (left >= 0.0f)
            {
                rig->ankles = std::array{static_cast<std::uint16_t>(left), static_cast<std::uint16_t>(right)};
            }
            rig->stepHeight = step;
            rig->soleHeight = sole;
            rig->fadeSeconds = fade;
            rig->maxSlopeDegrees = slope;
            object.mesh->animation->rig = std::move(rig);
        }
        auto tail = events == std::string_view::npos ? std::string_view{} : playback.substr(events);
        while (!tail.empty())
        {
            tail.remove_prefix(1);
            const auto end = tail.find('|');
            const auto marker = parse_numbers<3>(tail.substr(0, end));
            if (!marker.has_value() || object.mesh->animationMarkers.size() >= k_maxAnimationMarkers)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_animation_marker"});
            }
            const auto &[index, seconds, eventId] = *marker.try_value();
            if (index < 0.0f || index > k_maxClip || std::trunc(index) != index ||
                eventId < 1.0f || eventId > k_maxClip || std::trunc(eventId) != eventId)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_animation_marker_id"});
            }
            object.mesh->animationMarkers.push_back(
                {static_cast<std::uint16_t>(index), seconds, static_cast<std::uint16_t>(eventId)});
            if (end == std::string_view::npos)
            {
                break;
            }
            tail.remove_prefix(end);
        }
    }
    if (const auto record = a_values[k_locomotionField]; !record.empty())
    {
        constexpr std::string_view k_graph = "/graph:";
        const auto start = record.find(k_graph);
        const auto value = record.substr(0, start);
        const bool synchronized = value.ends_with("/sync");
        const auto fields = parse_numbers<6>(synchronized ? value.substr(0, value.size() - 5) : value);
        if (!object.mesh || !fields.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_locomotion"});
        }
        const auto &[idle, walk, run, minWalk, minRun, blend] = *fields.try_value();
        const auto isClip = [](float a_value)
        {
            return a_value >= 0.0f && a_value <= (std::numeric_limits<std::uint16_t>::max)() &&
                   std::trunc(a_value) == a_value;
        };
        if (!isClip(idle) || !isClip(walk) || !isClip(run))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_locomotion_clip"});
        }
        object.mesh->locomotion = AnimationLocomotion{
            {static_cast<std::uint16_t>(idle), static_cast<std::uint16_t>(walk), static_cast<std::uint16_t>(run)},
            minWalk, minRun, blend, synchronized};
        if (start != std::string_view::npos)
        {
            // 先頭 3 状態は旧フィールドを利用する。追加ノードは 1 件ずつ上限と型を検査する
            auto &graph = *object.mesh->locomotion;
            auto tail = record.substr(start + k_graph.size());
            auto end = tail.find('/');
            const auto values = parse_numbers<7>(tail.substr(0, end));
            if (!values.has_value())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.motion_graph"});
            }
            const auto &parameters = *values.try_value();
            graph.exitRatios = {parameters[0], parameters[1]};
            graph.blendWeights = {parameters[2], parameters[3]};
            graph.transitions = {parameters[4], parameters[5], parameters[6]};
            while (end != std::string_view::npos)
            {
                tail.remove_prefix(end + 1);
                end = tail.find('/');
                const auto state = parse_numbers<4>(tail.substr(0, end));
                if (!state.has_value() || graph.extraCount >= graph.extraStates.size() ||
                    !isClip((*state.try_value())[0]))
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.motion_state"});
                }
                const auto &valuesForState = *state.try_value();
                graph.extraStates[graph.extraCount++] = {
                    static_cast<std::uint16_t>(valuesForState[0]), valuesForState[1], valuesForState[2],
                    valuesForState[3]};
            }
        }
    }
    if (const auto value = a_values[k_lineRendererField]; !value.empty())
    {
        const auto fields = parse_numbers<10>(value);
        if (!fields.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.line_fields"});
        }
        const auto &[ax, ay, az, bx, by, bz, red, green, blue, alpha] = *fields.try_value();
        object.line = RenderLine{{ax, ay, az}, {bx, by, bz}, {red, green, blue, alpha}};
    }
    if (!a_values[7].empty())
        object.material = SceneMaterialDescriptor{std::string(a_values[7])};
    const std::span values(a_values);
    auto collider = read_collider(object, values.subspan<8, 6>());
    if (!collider.has_value())
    {
        return collider;
    }
    if (!a_values[k_decalField].empty())
    {
        if (!object.material || a_values[k_decalField] != "true")
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.material_decal"});
        }
        object.material->isDecal = true;
    }
    if (const auto value = a_values[k_colliderLayerField]; !value.empty())
    {
        unsigned layer = 0;
        if (!object.collider || !text::parse_number(value, layer) || layer > k_maxColliderLayer)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.collider_layer"});
        }
        object.collider->layer = static_cast<std::uint8_t>(layer);
    }
    if (const auto value = a_values[k_continuousField]; !value.empty())
    {
        if (!object.collider || !object.collider->isTrigger || (value != "0" && value != "1"))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.continuous_trigger"});
        }
        object.collider->continuousTrigger = value == "1";
    }
    if (const auto value = a_values[k_triggerLayersField]; !value.empty())
    {
        if (!object.collider || !object.collider->isTrigger ||
            !text::parse_number(value, object.collider->triggerLayers))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.trigger_layers"});
        }
    }
    auto rigidBody = read_rigid_body(object, values.subspan<14, 3>());
    if (!rigidBody.has_value())
    {
        return rigidBody;
    }
    auto pointLight = read_point_light(object, values.subspan<17, 3>(), values[k_pointShadowField]);
    if (!pointLight.has_value())
    {
        return pointLight;
    }
    auto directionalLight = read_directional_light(object, values.subspan<k_directionalLightField, 3>());
    if (!directionalLight.has_value())
    {
        return directionalLight;
    }
    auto spotLight = read_spot_light(object, values.subspan<k_spotLightField, 6>());
    if (!spotLight.has_value())
    {
        return spotLight;
    }
    auto audio = read_audio_source(object, values.subspan<20, 4>());
    if (!audio.has_value())
    {
        return audio;
    }
    if (!values[k_audioSettingsField].empty())
    {
        const auto fields = parse_numbers<7>(values[k_audioSettingsField]);
        if (!object.audioSource || !fields.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.audio_settings"});
        }
        const auto &v = *fields.try_value();
        if ((v[0] != 1 && v[0] != 2) || (v[1] != 0 && v[1] != 1) || (v[2] != 0 && v[2] != 1))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.audio_flags"});
        }
        object.audioSource->settings = {v[0] == 1 ? AudioBus::Bgm : AudioBus::Sfx, v[1] == 1, v[2] == 1,
                                        v[3], v[4], v[5], v[6]};
    }
    if (!values[k_effectAssetField].empty() || !values[k_effectAutoplayField].empty())
    {
        if (values[k_effectAutoplayField] != "true" && values[k_effectAutoplayField] != "false")
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.effect_fields"});
        }
        object.effect = SceneEffectDescriptor{std::string(values[k_effectAssetField]),
                                              values[k_effectAutoplayField] == "true"};
    }
    if (!values[k_navigationField].empty())
    {
        const auto fields = parse_numbers<13>(values[k_navigationField]);
        if (!fields.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.navigation_fields"});
        }
        const auto &[role, x, y, z, radius, height, step, slope, speed, move, goalX, goalY, goalZ] = *fields.try_value();
        if (!(role == 0 || role == 1 || role == 2 || role == 3) || !(move == 0 || move == 1))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.navigation_role"});
        }
        object.navigation = NavigationSettings{static_cast<NavigationRole>(role), {x, y, z}, radius, height,
                                               step, slope, speed, move != 0, {goalX, goalY, goalZ}};
    }
    if (!values[k_splineField].empty())
    {
        auto spline = read_spline(values[k_splineField]);
        if (!spline.has_value())
        {
            return Result<void>::failure(*spline.try_error());
        }
        object.spline = spline.take_value();
    }
    if (!values[k_splineMotionField].empty() &&
        (!object.spline || !read_spline_motion(values[k_splineMotionField], *object.spline)))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.spline.motion"});
    }
    if (!values[k_navigationOptionsField].empty())
    {
        // グループ ID は float に変換せず、32 bit 整数のまま往復させる
        auto data = values[k_navigationOptionsField];
        const auto comma = data.find(',');
        if (!object.navigation || comma == std::string_view::npos ||
            !text::parse_number(data.substr(0, comma), object.navigation->connectionGroup))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.navigation_group"});
        }
        auto fields = parse_numbers<4>(data.substr(comma + 1));
        if (!fields.has_value())
        {
            return Result<void>::failure(*fields.try_error());
        }
        const auto &[source, link, both, enabled] = *fields.try_value();
        if (source < 0 || source > 3 || source != std::floor(source) ||
            link < 0 || link > 2 || link != std::floor(link) ||
            (both != 0 && both != 1) || (enabled != 0 && enabled != 1))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.navigation_options"});
        }
        object.navigation->source = static_cast<NavigationSource>(source);
        object.navigation->linkKind = static_cast<NavigationLinkKind>(link);
        object.navigation->bidirectional = both != 0;
        object.navigation->isEnabled = enabled != 0;
    }
    if (!values[k_gameUiField].empty() || !values[k_gameUiField + 1].empty() || !values[k_gameUiField + 2].empty())
    {
        const auto fields = parse_numbers<10>(values[k_gameUiField]);
        if (!fields.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.ui_fields"});
        }
        const auto &[kind, layout, anchorX, anchorY, offsetX, offsetY, width, height, spacing, initial] =
            *fields.try_value();
        if (kind < 0.0f || kind > static_cast<float>(GameUiElementKind::Image) || std::trunc(kind) != kind ||
            layout < 0.0f || layout > static_cast<float>(GameUiChildLayout::Vertical) || std::trunc(layout) != layout)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.ui_kind"});
        }
        object.gameUi = GameUiElement{static_cast<GameUiElementKind>(kind), static_cast<GameUiChildLayout>(layout),
            {anchorX, anchorY}, {offsetX, offsetY}, {width, height}, spacing, initial,
            std::string(values[k_gameUiField + 1]), std::string(values[k_gameUiField + 2])};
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
    // 作成時に未知の種別は拒否済み。読込側と同じ Metadata から保存用 Tag を選ぶ
    const auto format = script_property_format(a_value.kind);
    a_text += format.tag;
    a_text += ':';
    if (format.valueKind == PropertyValueKind::Number)
    {
        std::array<char, 64> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), a_value.number,
                                              std::chars_format::general, std::numeric_limits<double>::max_digits10);
        a_text.append(buffer.data(), converted.ptr);
    }
    else if (format.valueKind == PropertyValueKind::Boolean)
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
    else if (format.valueKind == PropertyValueKind::String)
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

/// @brief 距離表は書き出さず、丸め直しで制御点が変化しない精度で保存する
void append_spline(std::string &a_text, const SceneSplineDescriptor &a_spline)
{
    a_text += a_spline.isClosed ? "spline.path=closed" : "spline.path=open";
    for (const auto &point : a_spline.points)
    {
        a_text += '|';
        a_text += k_splineModes[static_cast<std::size_t>(point.interpolation)];
        for (const auto &vector : {point.position, point.inTangent, point.outTangent})
        {
            for (const float value : {vector.x, vector.y, vector.z})
            {
                a_text += ',';
                append_number(a_text, value);
            }
        }
    }
    a_text += '\n';
    // 速度 1、再生 1 回、マーカーなしの既存経路は従来の 1 行のまま残す
    if (!a_spline.motion.loop && a_spline.motion.markers.empty() &&
        std::ranges::all_of(a_spline.points, [](const auto &a_point) { return a_point.speed == 1.0f; }))
    {
        return;
    }
    a_text += a_spline.motion.loop ? "spline.motion=loop" : "spline.motion=once";
    for (const auto &point : a_spline.points)
    {
        a_text += ',';
        append_number(a_text, point.speed);
    }
    for (const auto &marker : a_spline.motion.markers)
    {
        a_text += '|';
        append_number(a_text, marker.distance);
        a_text += ',';
        a_text += marker.name;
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

/// @brief 親の拡縮を反映した寸法と剛体の組み合わせを、Scene の公開前に検証する
Result<void> validate_physics(const SceneObjectDescriptor &a_object, const math::float4x4 &a_world)
{
    if (a_object.collider)
    {
        const auto &collider = *a_object.collider;
        if (!collider.isTrigger && (collider.continuousTrigger || collider.triggerLayers != ~std::uint32_t{0}))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.trigger_settings"});
        }
        if (collider.layer > k_maxColliderLayer)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.collider.layer:" + a_object.objectId});
        }
        const auto geometry = resolve_collider_geometry(collider, a_world);
        if (!geometry.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                "Scene." + geometry.try_error()->operation + " object=" + a_object.objectId});
        }
        if (collider.shape == SceneColliderShape::Mesh &&
            (!a_object.mesh || collider.isTrigger ||
             (a_object.rigidBody && a_object.rigidBody->motion != SceneRigidBodyMotion::Static)))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                                          "Scene.collider.mesh_requires_static_model:" + a_object.objectId});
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
Result<std::vector<std::optional<std::size_t>>> resolve_parents(const SceneDescriptor &a_descriptor,
                                                               std::span<math::float4x4> a_physicsTransforms)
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
            if (!a_physicsTransforms.empty())
            {
                // 親は解決済みなので Local を World に上書きできる。非一様拡縮と子の回転も実行時と同じ順で合成する
                auto &world = a_physicsTransforms[*it];
                if (const auto parent = parents[*it])
                {
                    world = world * a_physicsTransforms[*parent];
                }
                if (object.collider || object.rigidBody)
                {
                    auto physics = validate_physics(object, world);
                    if (!physics.has_value())
                    {
                        return parentResult::failure(*physics.try_error());
                    }
                }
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

std::optional<SpotLightAngleCosines> spot_light_angle_cosines(float a_innerDegrees, float a_outerDegrees) noexcept
{
    if (!(a_innerDegrees >= 0.0f && a_innerDegrees < a_outerDegrees && a_outerDegrees < 90.0f))
    {
        return std::nullopt;
    }
    // Shader は Float の Cosine の差で減衰幅を求める。度数の差が丸めで消える組を拒否する
    const auto innerCosine = static_cast<float>(std::cos(math::degrees_to_radians(double{a_innerDegrees})));
    const auto outerCosine = static_cast<float>(std::cos(math::degrees_to_radians(double{a_outerDegrees})));
    return innerCosine > outerCosine ? std::optional{SpotLightAngleCosines{innerCosine, outerCosine}} : std::nullopt;
}

Scene::Scene(SceneDescriptor a_descriptor, std::vector<std::optional<std::size_t>> a_parents)
    : m_descriptor(std::move(a_descriptor)), m_parents(std::move(a_parents))
{
}

Result<Scene> Scene::create(SceneDescriptor a_descriptor)
{
    try
    {
        if ((a_descriptor.formatVersion < 1 || a_descriptor.formatVersion > k_prefabBaselineSceneVersion) ||
            !is_valid_uuid_text(a_descriptor.sceneId) || !valid_name(a_descriptor.name))
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.descriptor"});
        if (a_descriptor.navigationBake.size() > k_maxBakeText ||
            !std::ranges::all_of(a_descriptor.navigationBake, [](unsigned char a_byte)
            {
                return a_byte >= 33 && a_byte <= 126;
            }))
        {
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.navigation_bake"});
        }
        if (!a_descriptor.navigationBake.empty() || std::ranges::any_of(a_descriptor.objects, has_navigation_options))
        {
            a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_navigationSceneVersion);
        }
        if (!a_descriptor.audioMixer.valid())
        {
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.audio_mixer"});
        }
        if (a_descriptor.audioMixer != AudioMixerSettings{})
        {
            a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_m26SceneVersion);
        }
        bool hasListener = false;
        if (const auto &ambientLight = a_descriptor.ambientLight)
        {
            if (!valid_light(ambientLight->color, ambientLight->intensity))
            {
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.ambient_light"});
            }
            a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_lightingSceneVersion);
        }
        if (const auto &skybox = a_descriptor.skybox)
        {
            if (!is_valid_asset_id(skybox->textureAssetId) || !std::isfinite(skybox->rotationRadians) ||
                !std::isfinite(skybox->intensity) || skybox->intensity < 0.0f ||
                !std::isfinite(skybox->diffuseIblIntensity) || skybox->diffuseIblIntensity < 0.0f ||
                !std::isfinite(skybox->specularIblIntensity) || skybox->specularIblIntensity < 0.0f ||
                (skybox->cookedDiffuseIbl && (!skybox->isDiffuseIblEnabled ||
                    !std::ranges::all_of(*skybox->cookedDiffuseIbl, math::is_finite<math::float3>))))
            {
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.skybox"});
            }
            a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_skyboxSceneVersion);
            if (skybox->isDiffuseIblEnabled || skybox->diffuseIblIntensity != 1.0f)
            {
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_diffuseIblSceneVersion);
            }
            if (skybox->isSpecularIblEnabled || skybox->specularIblIntensity != 1.0f || skybox->hasCookedSpecularIbl)
            {
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_specularIblSceneVersion);
            }
        }
        // 親を持つ Collider がある場合だけ、後段の階層解決まで各 Local 行列を保持する
        const bool hasChildCollider = std::ranges::any_of(a_descriptor.objects, [](const auto &a_object)
        {
            return a_object.parentObjectId && a_object.collider;
        });
        std::vector<math::float4x4> physicsTransforms;
        if (hasChildCollider)
        {
            physicsTransforms.reserve(a_descriptor.objects.size());
        }
        std::unordered_set<std::string_view> ids;
        std::unordered_map<std::string_view, std::shared_ptr<const AnimationController>> controllers;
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
                if (const auto &rail = camera.rail)
                {
                    // 参照先の削除後も Scene を開けるように、未解決 ID は実体化時に扱う
                    if (!is_valid_uuid_text(rail->splineId) || rail->splineId == object.objectId ||
                        (!rail->lookAtId.empty() &&
                         (!is_valid_uuid_text(rail->lookAtId) || rail->lookAtId == object.objectId)) ||
                        !rail->settings.is_valid())
                    {
                        return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.camera_rail"});
                    }
                    a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_splineSceneVersion);
                }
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
            if (object.mesh && !object.mesh->animationMarkers.empty() &&
                (!object.mesh->animation || !is_valid_animation_markers(object.mesh->animationMarkers)))
            {
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_animation_markers"});
            }
            if (object.mesh && object.mesh->animation)
            {
                if (is_builtin_mesh_id(object.mesh->assetId) ||
                    !is_valid_animation_playback(*object.mesh->animation))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_animation"});
                }
            }
            if (object.mesh && object.mesh->locomotion &&
                (is_builtin_mesh_id(object.mesh->assetId) || !is_valid_animation_locomotion(*object.mesh->locomotion)))
            {
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_locomotion"});
            }
            if (object.mesh && object.mesh->controller)
            {
                auto &controller = object.mesh->controller;
                if (is_builtin_mesh_id(object.mesh->assetId) || object.mesh->locomotion)
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.mesh_controller"});
                }
                // Editor で別々に読み込んだ同一 ID の定義もまとめ、異なる内容を黙って上書きしない
                const auto [found, inserted] = controllers.try_emplace(controller->id, controller);
                if (inserted)
                {
                    if (!is_valid_animation_controller(*controller))
                    {
                        return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.controller_definition"});
                    }
                }
                else if (controller != found->second)
                {
                    if (*controller != *found->second)
                    {
                        return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.controller_conflict"});
                    }
                    controller = found->second;
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_controllerSceneVersion);
            }
            if (object.line && !is_valid_render_line(*object.line))
            {
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.line"});
            }
            if (uses_m26_fields(object))
            {
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_m26SceneVersion);
            }
            if (const auto &spline = object.spline)
            {
                if (spline->points.size() < 2 || !spline->motion.is_valid() ||
                    !std::ranges::all_of(spline->points, [](const math::SplineControlPoint &a_point)
                    {
                        return a_point.is_finite() && a_point.has_valid_interpolation() && a_point.has_valid_speed();
                    }))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.spline"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_splineSceneVersion);
            }
            if (object.navigation && !object.navigation->valid())
            {
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.navigation"});
            }
            if (object.gameUi && (!valid_game_ui_element(*object.gameUi) ||
                (!object.gameUi->text.empty() && !valid_name(object.gameUi->text, k_maxGameUiTextBytes)) ||
                (!object.gameUi->textureAssetId.empty() && (object.gameUi->kind != GameUiElementKind::Image ||
                                                           !is_valid_uuid_text(object.gameUi->textureAssetId)))))
            {
                return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.ui"});
            }
            if (uses_extended_object_components(object))
            {
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_objectComponentsSceneVersion);
            }
            if (uses_animation_physics_fields(object))
            {
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_animationPhysicsSceneVersion);
            }
            if (object.mesh && object.mesh->modelMeshIndex)
            {
                if (is_builtin_mesh_id(object.mesh->assetId))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.model_mesh_index"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_modelMeshSceneVersion);
            }
            if (object.material)
            {
                if (object.mesh.has_value() == object.material->isDecal || !is_valid_asset_id(object.material->assetId))
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.material_asset"});
                a_descriptor.formatVersion =
                    (std::max)(a_descriptor.formatVersion, object.material->isDecal ? k_decalSceneVersion : 3u);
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
            if (hasChildCollider)
            {
                physicsTransforms.push_back(*matrix.try_value());
            }
            else if (object.collider || object.rigidBody)
            {
                auto physics = validate_physics(object, *matrix.try_value());
                if (!physics.has_value())
                {
                    return Result<Scene>::failure(*physics.try_error());
                }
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
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion,
                    light->castsShadow ? k_pointShadowSceneVersion : k_lightingSceneVersion);
            }
            if (const auto &light = object.directionalLight)
            {
                if (!valid_light(light->color, light->intensity))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.directional_light"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion,
                    light->castsShadow ? k_directionalShadowSceneVersion : k_directionalLightSceneVersion);
            }
            if (const auto &light = object.spotLight)
            {
                if (!valid_light(light->color, light->intensity) || !valid_positive(light->range) ||
                    !is_valid_spot_light_angles(light->innerAngleDegrees, light->outerAngleDegrees))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.spot_light"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion,
                    light->castsShadow ? k_spotShadowSceneVersion : k_spotLightSceneVersion);
            }
            if (const auto &audio = object.audioSource)
            {
                if ((!audio->clipAssetId.empty() && !is_valid_uuid_text(audio->clipAssetId)) ||
                    !std::isfinite(audio->volume) || audio->volume < 0.0f || audio->volume > 1.0f ||
                    !audio->settings.valid() || (hasListener && audio->settings.isListener))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.audio_source"});
                }
                hasListener = hasListener || audio->settings.isListener;
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_audioSceneVersion);
            }
            if (const auto &effect = object.effect)
            {
                if (!effect->effectAssetId.empty() && !is_valid_asset_id(effect->effectAssetId))
                {
                    return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Scene.effect_asset"});
                }
                a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_effectSceneVersion);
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
        // 最後の継承 Object を削除して通常の Prefab に暗黙変換することを防ぐ
        if (!a_descriptor.prefabBasePlacementId.empty() &&
            std::ranges::none_of(a_descriptor.objects,
                                 [&](const auto &a_item)
                                 {
                                     return a_item.prefabLink &&
                                            a_item.prefabLink->placementId == a_descriptor.prefabBasePlacementId &&
                                            a_item.prefabLink->baseline;
                                 }))
        {
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "Prefab.variant.base_missing"});
        }
        if (std::ranges::any_of(a_descriptor.objects, [](const auto &a_item) { return a_item.prefabLink.has_value(); }))
        {
            auto linked = validate_prefab_links(a_descriptor);
            if (!linked.has_value())
            {
                return Result<Scene>::failure(*linked.try_error());
            }
            const bool hasBaseline = std::ranges::any_of(a_descriptor.objects, [](const auto &a_object)
            { return a_object.prefabLink && a_object.prefabLink->baseline; });
            a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion,
                hasBaseline ? k_prefabBaselineSceneVersion : k_prefabLinkSceneVersion);
        }
        if (!a_descriptor.timelines.empty())
        {
            // 全 Object の検証後に解決し、後方参照や Hierarchy の並べ替えを許可する
            auto valid = validate_timelines(a_descriptor);
            if (!valid.has_value())
            {
                return Result<Scene>::failure(*valid.try_error());
            }
            a_descriptor.formatVersion = (std::max)(a_descriptor.formatVersion, k_timelineSceneVersion);
        }
        auto parents = resolve_parents(a_descriptor, physicsTransforms);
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
enum class DefinitionSource
{
    Scene,
    Prefab,
    PackedScene,
};

/// @brief 制作本文に許される大きさは変えず、製品でのみ Cook が先頭に追加した IBL 行を別枠で数える
bool fits_definition_budget(std::string_view a_text, DefinitionSource a_source) noexcept
{
    if (a_source != DefinitionSource::PackedScene)
    {
        return a_text.size() <= k_maxSceneAssetBytes;
    }
    if (a_text.size() > k_maxPackedSceneBytes)
    {
        return false;
    }

    // CookGameAssets は鏡面フラグ、拡散係数、元の本文の順に出力する。値と重複は通常の解析で検証する
    const auto total = a_text.size();
    for (const auto key : {k_skyboxKeys[8], k_skyboxKeys[5]})
    {
        if (a_text.starts_with(key) && a_text.size() > key.size() && a_text[key.size()] == '=')
        {
            const auto end = a_text.find('\n');
            if (end == std::string_view::npos || end <= key.size() + 1)
            {
                return false;
            }
            a_text.remove_prefix(end + 1);
        }
    }
    return total - a_text.size() <= k_maxSceneCookHeaderBytes && a_text.size() <= k_maxSceneAssetBytes;
}

/// @brief ファイルからの読み込みで本文上限に達した場合は対象のパスも診断する
Result<std::vector<std::byte>> read_definition(IFileSystem &a_files, const Path &a_file)
{
    auto bytes = a_files.read_all(a_file, k_maxSceneAssetBytes);
    if (auto *error = bytes.try_error(); error && error->operation == "FileSystem.read_all.limit")
    {
        error->operation = "Scene.size_limit: " + a_file.utf8() + " > " + std::to_string(k_maxSceneAssetBytes) + " bytes";
    }
    return bytes;
}

/// @brief Scene と Prefab のヘッダーを区別し、Object と親参照を共通の定義に読む
Result<SceneDescriptor> parse_objects(std::string_view a_text, DefinitionSource a_source, bool a_allowNested = true)
{
    using parseResult = Result<SceneDescriptor>;
    try
    {
        if (!fits_definition_budget(a_text, a_source))
        {
            return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.size_limit"});
        }
        if (!is_valid_utf8_text(a_text))
        {
            return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.text"});
        }
        const bool isPrefab = a_source == DefinitionSource::Prefab;
        SceneDescriptor descriptor;
        const auto &headerKeys = isPrefab ? k_prefabKeys : k_sceneKeys;
        std::array<std::string_view, k_sceneKeys.size()> header{};
        std::array<std::string_view, k_ambientLightKeys.size()> ambientLight{};
        bool hasAudioMixer = false;
        std::array<std::string_view, k_skyboxKeys.size()> skybox{};
        std::array<std::string_view, k_objectKeys.size()> object{};
        std::array<std::string_view, k_transformKeys.size()> transform{};
        std::vector<ParsedScript> scripts;
        std::vector<SceneMaterialSlotOverride> materialSlots;
        // 定義が後の Object にあっても解決できるよう、参照は全 Object の読込後に関連付ける
        std::unordered_map<std::string_view, std::shared_ptr<const AnimationController>> controllers;
        std::vector<std::pair<std::size_t, std::string_view>> controllerReferences;
        std::string_view objectId;
        std::string_view parentId;
        std::string_view prefabSourceId;
        std::optional<PrefabObjectLink> prefabLink;
        prefabBaselines baselines;
        bool hasDirectionalShadow = false;
        bool hasSpotShadow = false;
        bool hasPointShadow = false;
        bool hasScripts = false;
        bool hasParents = false;
        bool hasPrefabSource = false;
        bool hasMaterialSlots = false;
        const auto finish = [&]
        {
            auto finished = finish_object(descriptor, objectId, object, transform, scripts);
            if (finished.has_value() && (!object[k_controllerIdField].empty() || !object[k_controllerField].empty()))
            {
                const auto id = object[k_controllerIdField];
                if (!is_valid_uuid_text(id) || objectId.empty() || !descriptor.objects.back().mesh)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.controller_id"});
                }
                controllerReferences.emplace_back(descriptor.objects.size() - 1, id);
                if (const auto definition = object[k_controllerField]; !definition.empty())
                {
                    auto parsed = parse_animation_controller(definition);
                    if (!parsed.has_value())
                    {
                        return Result<void>::failure(*parsed.try_error());
                    }
                    if (parsed.try_value()->id != id)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.controller_id"});
                    }
                    auto controller = std::make_shared<const AnimationController>(parsed.take_value());
                    if (!controllers.try_emplace(id, std::move(controller)).second)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidArgument, "Scene.controller_duplicate"});
                    }
                }
            }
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
            if (finished.has_value() && prefabLink)
            {
                descriptor.objects.back().prefabLink = std::move(prefabLink);
                prefabLink.reset();
            }
            if (finished.has_value() && !materialSlots.empty())
            {
                descriptor.objects.back().materialSlotOverrides = std::move(materialSlots);
                materialSlots.clear();
                hasMaterialSlots = true;
            }
            return finished;
        };
        text::Lines lines(a_text);
        while (const auto row = lines.next())
        {
            const auto line = row->text;
            if (line.empty() || line.starts_with('#'))
            {
                continue;
            }
            if (line.starts_with('['))
            {
                if (!line.starts_with("[object ") || !line.ends_with(']'))
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.object_section"});
                auto finished = finish();
                if (!finished.has_value())
                    return parseResult::failure(*finished.try_error());
                objectId = text::trim(line.substr(8, line.size() - 9));
                if (!is_valid_uuid_text(objectId))
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.object_id"});
                object = {};
                transform = {};
                scripts.clear();
                continue;
            }
            const auto pair = row->key_value();
            if (!pair)
            {
                return parseResult::failure(row->invalid("Scene.syntax"));
            }
            const auto &[key, value] = *pair;
            const bool variant = isPrefab && a_allowNested && header[0] == k_variantPrefabVersion;
            const bool allowLinks = !isPrefab || variant || (a_allowNested && header[0] == k_nestedPrefabVersion);
            if (variant && objectId.empty() && key == "prefab.base")
            {
                if (!descriptor.prefabBasePlacementId.empty() || !is_valid_uuid_text(value))
                {
                    return parseResult::failure(row->invalid("Prefab.variant.base"));
                }
                descriptor.prefabBasePlacementId = value;
                continue;
            }
            if (allowLinks && objectId.empty() && key == "prefab.baseline")
            {
                auto read = read_prefab_baseline(baselines, value);
                if (!read.has_value())
                {
                    return parseResult::failure(*read.try_error());
                }
                continue;
            }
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
                    return parseResult::failure({ErrorCategory::InvalidArgument, isPrefab ? "Prefab.parent_id" : "Scene.parent_id"});
                }
                parentId = value;
                continue;
            }
            if (!objectId.empty() && key == "prefab.sourceId")
            {
                if (!allowLinks || !prefabSourceId.empty() || !is_valid_uuid_text(value))
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.prefab_source_id"});
                }
                prefabSourceId = value;
                continue;
            }
            if (!objectId.empty() && allowLinks && (key == "prefab.link" || key == "prefab.script"))
            {
                auto linked = read_prefab_link(prefabLink, key, value);
                if (!linked.has_value())
                {
                    return parseResult::failure(*linked.try_error());
                }
                continue;
            }
            if (!objectId.empty() && key.starts_with("script."))
            {
                if (isPrefab && header[0] != "2" && header[0] != "3" && header[0] != k_pointLightPrefabVersion &&
                    header[0] != k_audioPrefabVersion && header[0] != k_materialSlotPrefabVersion &&
                    header[0] != k_modelMeshPrefabVersion && header[0] != k_directionalLightPrefabVersion &&
                    header[0] != k_directionalShadowPrefabVersion && header[0] != k_spotLightPrefabVersion &&
                    header[0] != k_spotShadowPrefabVersion && header[0] != k_pointShadowPrefabVersion &&
                    header[0] != k_effectPrefabVersion && header[0] != k_objectComponentsPrefabVersion &&
                    header[0] != k_animationPhysicsPrefabVersion && header[0] != k_decalPrefabVersion &&
                    header[0] != k_m26PrefabVersion && header[0] != k_controllerPrefabVersion &&
                    header[0] != k_navigationPrefabVersion && header[0] != k_splinePrefabVersion &&
                    !allowLinks)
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
            if (objectId.empty() && !isPrefab && (key == "timeline" || key.starts_with("timeline.")))
            {
                auto stored = read_timeline_row(descriptor.timelines, *row, *pair);
                if (!stored.has_value())
                {
                    return parseResult::failure(*stored.try_error());
                }
                continue;
            }
            if (objectId.empty() && !isPrefab && key == "navigation.bake")
            {
                if (!descriptor.navigationBake.empty() || value.empty() || value.size() > k_maxBakeText)
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.navigation_bake"});
                }
                descriptor.navigationBake = value;
                continue;
            }
            if (objectId.empty() && !isPrefab && key == "audio.mixer")
            {
                const auto fields = parse_numbers<8>(value);
                if (hasAudioMixer || !fields.has_value())
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.audio_mixer"});
                }
                const auto &v = *fields.try_value();
                if (!std::all_of(v.begin() + 3, v.end(), [](float a_value)
                    { return a_value == 0.0f || a_value == 1.0f; }))
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.audio_mixer_flags"});
                }
                descriptor.audioMixer = {{v[0], v[1], v[2]}, {v[3] == 1, v[4] == 1, v[5] == 1},
                                         v[6] == 1, v[7] == 1};
                hasAudioMixer = true;
                continue;
            }
            if (objectId.empty() && !isPrefab && std::ranges::find(k_ambientLightKeys, key) != k_ambientLightKeys.end())
            {
                auto stored = store_value(k_ambientLightKeys, ambientLight, key, value);
                if (!stored.has_value())
                {
                    return parseResult::failure(*stored.try_error());
                }
                continue;
            }
            if (objectId.empty() && !isPrefab && std::ranges::find(k_skyboxKeys, key) != k_skyboxKeys.end())
            {
                auto stored = store_value(k_skyboxKeys, skybox, key, value);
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
            hasDirectionalShadow = hasDirectionalShadow || key == k_directionalShadowKey;
            hasSpotShadow = hasSpotShadow || key == k_spotShadowKey;
            hasPointShadow = hasPointShadow || key == k_pointShadowKey;
        }
        auto finished = finish();
        if (!finished.has_value())
            return parseResult::failure(*finished.try_error());
        for (const auto &[index, controllerId] : controllerReferences)
        {
            const auto found = controllers.find(controllerId);
            if (found == controllers.end())
            {
                return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.controller_missing"});
            }
            descriptor.objects[index].mesh->controller = found->second;
        }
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
        const bool hasSpotLights = std::ranges::any_of(descriptor.objects,
            [](const SceneObjectDescriptor &a_object) { return a_object.spotLight.has_value(); });
        const bool hasEffects = std::ranges::any_of(descriptor.objects,
            [](const SceneObjectDescriptor &a_object) { return a_object.effect.has_value(); });
        const bool hasAudioSources = std::ranges::any_of(descriptor.objects, [](const SceneObjectDescriptor &a_object)
        {
            return a_object.audioSource.has_value();
        });
        const bool hasModelMeshIndices = std::ranges::any_of(descriptor.objects,
            [](const SceneObjectDescriptor &a_object) { return a_object.mesh && a_object.mesh->modelMeshIndex; });
        const bool hasExtendedComponents = std::ranges::any_of(descriptor.objects, uses_extended_object_components);
        const bool hasDecals = std::ranges::any_of(descriptor.objects, [](const auto &a_object)
                                                    { return a_object.material && a_object.material->isDecal; });
        const bool hasAnimationPhysics = std::ranges::any_of(descriptor.objects, uses_animation_physics_fields);
        const bool hasM26 = hasAudioMixer || std::ranges::any_of(descriptor.objects, uses_m26_fields);
        if (isPrefab)
        {
            const bool variant = a_allowNested && header[0] == k_variantPrefabVersion;
            if (variant && descriptor.prefabBasePlacementId.empty())
            {
                return parseResult::failure({ErrorCategory::InvalidArgument, "Prefab.variant.base_missing"});
            }
            const bool nested = variant || (a_allowNested && header[0] == k_nestedPrefabVersion);
            const bool supportsSpline = nested || header[0] == k_splinePrefabVersion;
            const bool supportsNavigation = supportsSpline || header[0] == k_navigationPrefabVersion;
            const bool supportsControllers = supportsNavigation || header[0] == k_controllerPrefabVersion;
            const bool supportsM26 = supportsControllers || header[0] == k_m26PrefabVersion;
            const bool supportsDecals = supportsM26 || header[0] == k_decalPrefabVersion;
            const bool supportsAnimationPhysics = supportsDecals || header[0] == k_animationPhysicsPrefabVersion;
            const bool supportsNextComponents = supportsAnimationPhysics || header[0] == k_objectComponentsPrefabVersion;
            const bool supportsEffects = supportsNextComponents || header[0] == k_effectPrefabVersion;
            const bool supportsPointShadows = supportsEffects || header[0] == k_pointShadowPrefabVersion;
            const bool supportsSpotShadows = supportsPointShadows || header[0] == k_spotShadowPrefabVersion;
            const bool supportsSpotLights = supportsSpotShadows || header[0] == k_spotLightPrefabVersion;
            const bool supportsDirectionalShadows = supportsSpotLights || header[0] == k_directionalShadowPrefabVersion;
            const bool supportsDirectionalLights = supportsDirectionalShadows ||
                                                   header[0] == k_directionalLightPrefabVersion;
            const bool supportsModelMeshIndices = supportsDirectionalLights || header[0] == k_modelMeshPrefabVersion;
            const bool supportsMaterialSlots = supportsModelMeshIndices || header[0] == k_materialSlotPrefabVersion;
            const bool supportsAudio = supportsMaterialSlots || header[0] == k_audioPrefabVersion;
            const bool supportsPointLights = supportsAudio || header[0] == k_pointLightPrefabVersion;
            if ((!supportsPointLights && header[0] != "1" && header[0] != "2" && header[0] != "3") ||
                descriptor.objects.empty() || (header[0] != "3" && !supportsPointLights && hasPhysics) ||
                (hasPointLights && !supportsPointLights) || (hasAudioSources && !supportsAudio) ||
                (hasMaterialSlots && !supportsMaterialSlots) || (hasModelMeshIndices && !supportsModelMeshIndices) ||
                (hasDirectionalLights && !supportsDirectionalLights) ||
                (hasDirectionalShadow && !supportsDirectionalShadows) || (hasSpotLights && !supportsSpotLights) ||
                (hasSpotShadow && !supportsSpotShadows) || (hasPointShadow && !supportsPointShadows) ||
                (hasEffects && !supportsEffects) || (hasExtendedComponents && !supportsNextComponents) ||
                (hasAnimationPhysics && !supportsAnimationPhysics) || (hasDecals && !supportsDecals) ||
                (!supportsNavigation && std::ranges::any_of(descriptor.objects, has_navigation_options)) ||
                (!supportsSpline && std::ranges::any_of(descriptor.objects, has_spline)) ||
                (hasM26 && !supportsM26) || (!controllerReferences.empty() && !supportsControllers))
            {
                return parseResult::failure({ErrorCategory::InvalidArgument, "Prefab.descriptor"});
            }
            descriptor.formatVersion = header[0] == "3" ? 6u : header[0] == "2" ? 5u : hasMaterials ? 3u : 1u;
            if (supportsPointLights)
            {
                descriptor.formatVersion = supportsSpline ? k_splineSceneVersion
                                         : supportsNavigation ? k_navigationSceneVersion
                                         : supportsControllers ? k_controllerSceneVersion
                                         : supportsM26 ? k_m26SceneVersion
                                         : supportsDecals ? k_decalSceneVersion
                                         : supportsAnimationPhysics ? k_animationPhysicsSceneVersion
                    : supportsNextComponents ? k_objectComponentsSceneVersion
                    : supportsEffects ? k_effectSceneVersion
                    : supportsPointShadows ? k_pointShadowSceneVersion
                    : supportsSpotShadows ? k_spotShadowSceneVersion
                    : supportsSpotLights ? k_spotLightSceneVersion
                    : supportsDirectionalShadows ? k_directionalShadowSceneVersion
                    : supportsDirectionalLights ? k_directionalLightSceneVersion
                    : supportsModelMeshIndices ? k_modelMeshSceneVersion
                    : supportsMaterialSlots ? k_materialSlotSceneVersion
                    : supportsAudio ? k_audioSceneVersion : k_lightingSceneVersion;
            }
            if (nested)
            {
                if (baselines.empty())
                {
                    return parseResult::failure({ErrorCategory::InvalidArgument, "Prefab.nested.baseline"});
                }
                auto bound = bind_prefab_baselines(baselines, descriptor);
                if (!bound.has_value())
                {
                    return parseResult::failure(*bound.try_error());
                }
                descriptor.formatVersion = k_prefabBaselineSceneVersion;
            }
        }
        else
        {
            auto readAmbientLight = read_ambient_light(descriptor, ambientLight);
            if (!readAmbientLight.has_value())
            {
                return parseResult::failure(*readAmbientLight.try_error());
            }
            auto readSkybox = read_skybox(descriptor, skybox);
            if (!readSkybox.has_value())
            {
                return parseResult::failure(*readSkybox.try_error());
            }
            const bool hasExtended = std::ranges::any_of(descriptor.objects, [](const SceneObjectDescriptor &a_object)
            {
                return std::ranges::any_of(a_object.scripts, has_extended_properties);
            });
            std::uint32_t version = 0;
            if (!text::parse_number(header[0], version) || header[0].front() == '0' ||
                version < 1 || version > k_prefabBaselineSceneVersion)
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
                (version < k_directionalLightSceneVersion && hasDirectionalLights) ||
                (version < k_directionalShadowSceneVersion && hasDirectionalShadow) ||
                (version < k_spotLightSceneVersion && hasSpotLights) ||
                (version < k_spotShadowSceneVersion && hasSpotShadow) ||
                (version < k_pointShadowSceneVersion && hasPointShadow) ||
                (version < k_effectSceneVersion && hasEffects) ||
                (version < k_skyboxSceneVersion && descriptor.skybox) ||
                (version < k_diffuseIblSceneVersion && !skybox[3].empty()) ||
                (version < k_specularIblSceneVersion && (!skybox[6].empty() || !skybox[8].empty())) ||
                (version < k_objectComponentsSceneVersion && hasExtendedComponents) ||
                (version < k_animationPhysicsSceneVersion && hasAnimationPhysics) ||
                (version < k_decalSceneVersion && hasDecals) || (version < k_m26SceneVersion && hasM26) ||
                (version < k_controllerSceneVersion && !controllerReferences.empty()) ||
                (version < k_timelineSceneVersion && !descriptor.timelines.empty()) ||
                (version < k_prefabBaselineSceneVersion && !baselines.empty()) ||
                (version < k_prefabLinkSceneVersion &&
                 std::ranges::any_of(descriptor.objects, [](const auto &a_item) { return a_item.prefabLink.has_value(); })) ||
                (version < k_splineSceneVersion && std::ranges::any_of(descriptor.objects, has_spline)) ||
                (version < k_navigationSceneVersion && (!descriptor.navigationBake.empty() ||
                    std::ranges::any_of(descriptor.objects, has_navigation_options))))
            {
                return parseResult::failure({ErrorCategory::InvalidArgument, "Scene.formatVersion"});
            }
            descriptor.formatVersion = version;
            if (!baselines.empty())
            {
                auto bound = bind_prefab_baselines(baselines, descriptor);
                if (!bound.has_value())
                {
                    return parseResult::failure(*bound.try_error());
                }
            }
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
    auto parsed = parse_objects(a_text, DefinitionSource::Scene);
    return parsed.has_value() ? create(parsed.take_value()) : Result<Scene>::failure(*parsed.try_error());
}

Prefab::Prefab(Scene a_objects) : m_objects(std::move(a_objects))
{
}

Result<Prefab> Prefab::parse(std::string_view a_text)
{
    auto parsed = parse_objects(a_text, DefinitionSource::Prefab);
    if (!parsed.has_value())
    {
        return Result<Prefab>::failure(*parsed.try_error());
    }
    return compose(parsed.take_value());
}

Result<Prefab> Prefab::parse_snapshot(std::string_view a_text)
{
    auto parsed = parse_objects(a_text, DefinitionSource::Prefab, false);
    return parsed.has_value() ? create(parsed.take_value()) : Result<Prefab>::failure(*parsed.try_error());
}

bool Prefab::has_nested() const noexcept
{
    return std::ranges::any_of(m_objects.descriptor().objects,
                               [](const auto &a_item) { return a_item.prefabLink.has_value(); });
}

Result<Prefab> Prefab::create(SceneDescriptor a_descriptor)
{
    a_descriptor.prefabBasePlacementId.clear();
    for (auto &object : a_descriptor.objects)
    {
        object.prefabSourceId.reset();
        object.prefabLink.reset();
    }
    return compose(std::move(a_descriptor));
}

Result<Prefab> Prefab::compose(SceneDescriptor a_descriptor)
{
    if (a_descriptor.objects.empty() || a_descriptor.ambientLight || a_descriptor.skybox ||
        a_descriptor.audioMixer != AudioMixerSettings{} || !a_descriptor.timelines.empty())
    {
        return Result<Prefab>::failure({ErrorCategory::InvalidArgument, "Prefab.descriptor"});
    }
    for (const auto &object : a_descriptor.objects)
    {
        if (object.prefabLink && object.prefabLink->prefabId == a_descriptor.sceneId)
        {
            return Result<Prefab>::failure({ErrorCategory::InvalidArgument, "Prefab.nested.cycle:" + a_descriptor.sceneId});
        }
        if ((object.prefabSourceId && !object.prefabLink) || (object.prefabLink && !object.prefabLink->baseline))
        {
            return Result<Prefab>::failure({ErrorCategory::InvalidArgument, "Prefab.nested.baseline"});
        }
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
        auto bytes = read_definition(a_files, *file.try_value());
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
        auto bytes = read_definition(a_files, *file.try_value());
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
/// @brief 定義から ID を借用し、同じ資産を参照する Object が複数あっても用途ごとに一度だけ列挙する
std::set<std::pair<std::string_view, AssetKind>> collect_dependencies(const SceneDescriptor &a_descriptor,
                                                                    SceneDependencyUsage a_usage)
{
    std::set<std::pair<std::string_view, AssetKind>> ids;
    const bool isPack = a_usage == SceneDependencyUsage::Pack;
    if (a_descriptor.skybox)
    {
        ids.emplace(a_descriptor.skybox->textureAssetId, AssetKind::Texture);
    }
    for (const auto &timeline : a_descriptor.timelines)
    {
        for (const auto &track : timeline.tracks)
        {
            for (const auto &event : track.events)
            {
                // Prefab は出現時の遅延参照。音源は Pack で照合し、描画準備には Effect だけを渡す
                const auto kind = event.asset_kind();
                if (kind == AssetKind::Effect || (isPack && kind == AssetKind::Audio))
                {
                    ids.emplace(event.assetId, *kind);
                }
            }
        }
    }
    for (const auto &object : a_descriptor.objects)
    {
        if (object.mesh && (!isPack || !is_builtin_mesh_id(object.mesh->assetId)))
        {
            ids.emplace(object.mesh->assetId, AssetKind::Model);
        }
        if (object.material)
        {
            ids.emplace(object.material->assetId, AssetKind::Material);
        }
        for (const auto &slot : object.materialSlotOverrides)
        {
            ids.emplace(slot.materialAssetId, AssetKind::Material);
        }
        if (isPack && object.audioSource && !object.audioSource->clipAssetId.empty())
        {
            ids.emplace(object.audioSource->clipAssetId, AssetKind::Audio);
        }
        if (object.effect && !object.effect->effectAssetId.empty())
        {
            ids.emplace(object.effect->effectAssetId, AssetKind::Effect);
        }
        if (object.gameUi && !object.gameUi->textureAssetId.empty())
        {
            ids.emplace(object.gameUi->textureAssetId, AssetKind::Texture);
        }
    }
    return ids;
}

/// @brief Pack の索引にある重複や型違いと、本文に必要な依存の欠落を区別する
Result<void> verify_object_dependencies(const SceneDescriptor &a_descriptor, std::span<const AssetId> a_dependencies,
                                        std::string_view a_kind)
{
    auto expected = collect_dependencies(a_descriptor, SceneDependencyUsage::Pack);
    for (const auto &dependency : a_dependencies)
    {
        if (expected.erase({dependency.text(), dependency.kind()}) != 1)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                                          std::string(a_kind) + ".pack_dependency:" + dependency.text()});
        }
    }
    if (!expected.empty())
    {
        const std::string missingId(expected.begin()->first);
        return Result<void>::failure(
            {ErrorCategory::InvalidArgument, std::string(a_kind) + ".pack_dependency_missing:" + missingId});
    }
    return Result<void>::success();
}
} // namespace

Result<std::vector<AssetId>> Scene::direct_dependencies(SceneDependencyUsage a_usage) const
{
    using dependencyResult = Result<std::vector<AssetId>>;
    try
    {
        const auto ids = collect_dependencies(m_descriptor, a_usage);
        std::vector<AssetId> result;
        result.reserve(ids.size());
        for (const auto &[text, kind] : ids)
        {
            auto id = AssetId::parse(text, kind);
            if (!id.has_value())
            {
                return dependencyResult::failure(*id.try_error());
            }
            result.push_back(id.take_value());
        }
        return dependencyResult::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        return dependencyResult::failure({ErrorCategory::PlatformFailure, "Scene.dependencies.allocation"});
    }
}

Result<Scene> Scene::parse_packed(std::span<const std::byte> a_bytes, const AssetId &a_id,
                                  std::span<const AssetId> a_dependencies)
{
    try
    {
        if (a_id.kind() != AssetKind::Scene)
            return Result<Scene>::failure({ErrorCategory::InvalidArgument, "AssetPack.scene_kind:" + a_id.text()});
        auto parsed = parse_objects({a_bytes.empty() ? "" : reinterpret_cast<const char *>(a_bytes.data()), a_bytes.size()},
                                    DefinitionSource::PackedScene);
        if (!parsed.has_value())
        {
            return Result<Scene>::failure(*parsed.try_error());
        }
        auto scene = create(parsed.take_value());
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
        auto prefab = parse_snapshot({bytes.empty() ? "" : reinterpret_cast<const char *>(bytes.data()), bytes.size()});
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
            const bool hasDirectionalShadow = std::ranges::any_of(m_descriptor.objects,
                [](const SceneObjectDescriptor &a_object)
                { return a_object.directionalLight && a_object.directionalLight->castsShadow; });
            const bool hasSpotLights = std::ranges::any_of(m_descriptor.objects,
                [](const SceneObjectDescriptor &a_object) { return a_object.spotLight.has_value(); });
            const bool hasSpotShadow = std::ranges::any_of(m_descriptor.objects,
                [](const SceneObjectDescriptor &a_object) { return a_object.spotLight && a_object.spotLight->castsShadow; });
            const bool hasPointShadow = std::ranges::any_of(m_descriptor.objects,
                [](const SceneObjectDescriptor &a_object) { return a_object.pointLight && a_object.pointLight->castsShadow; });
            const bool hasEffects = std::ranges::any_of(m_descriptor.objects,
                [](const SceneObjectDescriptor &a_object) { return a_object.effect.has_value(); });
            const bool hasExtendedComponents = std::ranges::any_of(m_descriptor.objects, uses_extended_object_components);
            const bool hasAnimationPhysics = std::ranges::any_of(m_descriptor.objects, uses_animation_physics_fields);
            const bool hasDecals = std::ranges::any_of(m_descriptor.objects, [](const auto &a_object)
                                                        { return a_object.material && a_object.material->isDecal; });
            const bool hasControllers = std::ranges::any_of(m_descriptor.objects, [](const auto &a_object)
                                                            { return a_object.mesh && a_object.mesh->controller; });
            const bool nested = std::ranges::any_of(m_descriptor.objects,
                                                    [](const auto &a_item) { return a_item.prefabLink.has_value(); });
            text += !m_descriptor.prefabBasePlacementId.empty()                         ? k_variantPrefabVersion
                    : nested                                                            ? k_nestedPrefabVersion
                    : std::ranges::any_of(m_descriptor.objects, has_spline)             ? k_splinePrefabVersion
                    : std::ranges::any_of(m_descriptor.objects, has_navigation_options) ? k_navigationPrefabVersion
                    : hasControllers                                                    ? k_controllerPrefabVersion
                    : std::ranges::any_of(m_descriptor.objects, uses_m26_fields)        ? k_m26PrefabVersion
                    : hasDecals                                                         ? k_decalPrefabVersion
                    : hasAnimationPhysics   ? k_animationPhysicsPrefabVersion
                    : hasExtendedComponents ? k_objectComponentsPrefabVersion
                    : hasEffects            ? k_effectPrefabVersion
                    : hasPointShadow        ? k_pointShadowPrefabVersion
                    : hasSpotShadow         ? k_spotShadowPrefabVersion
                    : hasSpotLights         ? k_spotLightPrefabVersion
                    : hasDirectionalShadow  ? k_directionalShadowPrefabVersion
                    : hasDirectionalLights  ? k_directionalLightPrefabVersion
                    : hasModelMeshIndices   ? k_modelMeshPrefabVersion
                    : hasMaterialSlots      ? k_materialSlotPrefabVersion
                    : hasAudioSources       ? k_audioPrefabVersion
                    : hasPointLights        ? k_pointLightPrefabVersion
                                            : std::string_view{"3"};
            text += "\nprefabId=";
        }
        else
        {
            text = "formatVersion=" + std::to_string(m_descriptor.formatVersion) + "\nsceneId=";
        }
        text += m_descriptor.sceneId + "\nname=" + m_descriptor.name + "\n";
        if (a_isPrefab && !m_descriptor.prefabBasePlacementId.empty())
        {
            text += "prefab.base=" + m_descriptor.prefabBasePlacementId + '\n';
        }
        for (const auto &timeline : m_descriptor.timelines)
        {
            append_timeline(text, timeline);
        }
        if (!a_isPrefab && !m_descriptor.navigationBake.empty())
        {
            text += "navigation.bake=" + m_descriptor.navigationBake + '\n';
        }
        if (const auto &mixer = m_descriptor.audioMixer; mixer != AudioMixerSettings{})
        {
            append_values(text, "audio.mixer", mixer.gain[0], mixer.gain[1], mixer.gain[2], float(mixer.muted[0]),
                          float(mixer.muted[1]), float(mixer.muted[2]), float(mixer.bgmToSfx), float(mixer.sfxToBgm));
        }
        if (const auto &light = m_descriptor.ambientLight)
        {
            append_values(text, k_ambientLightKeys[0], light->color.x, light->color.y, light->color.z);
            append_values(text, k_ambientLightKeys[1], light->intensity);
        }
        if (const auto &skybox = m_descriptor.skybox)
        {
            text += std::string(k_skyboxKeys[0]) + '=' + skybox->textureAssetId + '\n';
            append_values(text, k_skyboxKeys[1], skybox->rotationRadians);
            append_values(text, k_skyboxKeys[2], skybox->intensity);
            if (skybox->isDiffuseIblEnabled || skybox->diffuseIblIntensity != 1.0f)
            {
                text += std::string(k_skyboxKeys[3]) + (skybox->isDiffuseIblEnabled ? "=true\n" : "=false\n");
                append_values(text, k_skyboxKeys[4], skybox->diffuseIblIntensity);
            }
            if (skybox->cookedDiffuseIbl)
            {
                text += std::string(k_skyboxKeys[5]) + '=';
                for (const auto &coefficient : *skybox->cookedDiffuseIbl)
                {
                    append_number(text, coefficient.x);
                    text += ',';
                    append_number(text, coefficient.y);
                    text += ',';
                    append_number(text, coefficient.z);
                    text += ',';
                }
                text.back() = '\n';
            }
            if (skybox->isSpecularIblEnabled || skybox->specularIblIntensity != 1.0f)
            {
                text += std::string(k_skyboxKeys[6]) + (skybox->isSpecularIblEnabled ? "=true\n" : "=false\n");
                append_values(text, k_skyboxKeys[7], skybox->specularIblIntensity);
            }
            if (skybox->hasCookedSpecularIbl)
            {
                text += std::string(k_skyboxKeys[8]) + "=true\n";
            }
        }
        if (m_descriptor.formatVersion >= k_prefabBaselineSceneVersion)
        {
            append_prefab_baselines(text, m_descriptor);
        }
        std::unordered_set<std::string_view> writtenControllers;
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
            if (object.prefabLink)
            {
                append_prefab_link(text, *object.prefabLink);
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
                if (const auto &rail = object.camera->rail)
                {
                    const auto &settings = rail->settings;
                    text += "camera.rail=" + rail->splineId + "|" + rail->lookAtId +
                            (settings.followTangent ? "|tangent|" : "|fixed|");
                    append_number(text, settings.startDistance);
                    for (const float value : {settings.playbackSpeed, settings.offset.x, settings.offset.y,
                                              settings.offset.z, settings.rollDegrees})
                    {
                        text += ',';
                        append_number(text, value);
                    }
                    text += '\n';
                }
            }
            if (object.mesh)
            {
                text += "mesh.assetId=" + object.mesh->assetId + '\n';
                if (const auto &controller = object.mesh->controller)
                {
                    // Pack でも外部ファイルを開かず復元できるよう、最初の参照に定義を一度だけ添える
                    text += "mesh.controllerId=" + controller->id + '\n';
                    if (writtenControllers.insert(controller->id).second)
                    {
                        auto definition = serialize_animation_controller(*controller);
                        if (!definition.has_value())
                        {
                            return Result<std::string>::failure(*definition.try_error());
                        }
                        text += "mesh.controller=" + *definition.try_value() + '\n';
                    }
                }
                if (object.mesh->modelMeshIndex)
                {
                    text += "mesh.modelMeshIndex=" + std::to_string(*object.mesh->modelMeshIndex) + '\n';
                }
                if (const auto &animation = object.mesh->animation)
                {
                    append_values(text, "mesh.animation", static_cast<float>(animation->clip), animation->startSeconds,
                                  animation->speed, animation->isPlaying ? 1.0f : 0.0f,
                                  animation->isLooping ? 1.0f : 0.0f,
                                  animation->fromClip ? static_cast<float>(*animation->fromClip) : -1.0f,
                                  animation->transitionSeconds);
                    text.pop_back();
                    if (animation->layers)
                    {
                        for (const auto &layer : *animation->layers)
                        {
                            text += ';';
                            append_number(text, static_cast<float>(layer.clip));
                            for (const auto value : {layer.startSeconds, layer.speed, layer.weight,
                                                     layer.isLooping ? 1.0f : 0.0f, layer.isAdditive ? 1.0f : 0.0f,
                                                     layer.fadeSeconds})
                            {
                                text += ',';
                                append_number(text, value);
                            }
                            if (layer.isTriggered)
                            {
                                text += '/';
                                append_number(text, static_cast<float>(layer.priority));
                                text += layer.canInterrupt ? ",1" : ",0";
                            }
                            for (std::size_t joint = 0; joint < layer.mask.size(); ++joint)
                            {
                                text += joint == 0 ? ':' : ',';
                                append_number(text, layer.mask[joint]);
                            }
                        }
                    }
                    for (const auto &marker : object.mesh->animationMarkers)
                    {
                        text += '|';
                        append_number(text, static_cast<float>(marker.clip));
                        text += ',';
                        append_number(text, marker.seconds);
                        text += ',';
                        append_number(text, static_cast<float>(marker.eventId));
                    }
                    if (const auto &rig = animation->rig)
                    {
                        text += '@';
                        append_number(text, rig->rootMotion ? static_cast<float>(*rig->rootMotion) : -1.0f);
                        for (const auto value : {rig->ankles ? static_cast<float>((*rig->ankles)[0]) : -1.0f,
                                                 rig->ankles ? static_cast<float>((*rig->ankles)[1]) : -1.0f,
                                                 rig->stepHeight, rig->soleHeight, rig->fadeSeconds, rig->maxSlopeDegrees})
                        {
                            text += ',';
                            append_number(text, value);
                        }
                    }
                    text += '\n';
                }
                if (const auto &locomotion = object.mesh->locomotion)
                {
                    const auto &clips = locomotion->clips;
                    append_values(text, "mesh.locomotion", static_cast<float>(clips[0]), static_cast<float>(clips[1]),
                                  static_cast<float>(clips[2]), locomotion->walkSpeed, locomotion->runSpeed,
                                  locomotion->blendSeconds);
                    if (locomotion->synchronizeStride)
                    {
                        text.pop_back();
                        text += "/sync\n";
                    }
                    if (locomotion->uses_graph_settings())
                    {
                        // 拡張設定を使用した場合だけバージョン 24 のグラフを追記する
                        text.pop_back();
                        text += "/graph:";
                        const auto list = [&text](const auto &a_values)
                        {
                            bool first = true;
                            for (const auto number : a_values)
                            {
                                if (!first)
                                {
                                    text += ',';
                                }
                                append_number(text, number);
                                first = false;
                            }
                        };
                        const auto &g = *locomotion;
                        list(std::array{g.exitRatios[0], g.exitRatios[1], g.blendWeights[0], g.blendWeights[1],
                                        g.transitions[0], g.transitions[1], g.transitions[2]});
                        for (std::size_t i = 0; i < g.extraCount; ++i)
                        {
                            text += '/';
                            const auto &s = g.extraStates[i];
                            list(std::array{static_cast<float>(s.clip), s.enterSpeed, s.exitRatio, s.transitionSeconds});
                        }
                        text += '\n';
                    }
                }
            }
            if (object.material)
            {
                text += "material.assetId=" + object.material->assetId + '\n';
                if (object.material->isDecal)
                {
                    text += "material.decal=true\n";
                }
            }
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
                if (collider->continuousTrigger)
                {
                    text += "collider.continuousTrigger=1\n";
                }
                if (collider->triggerLayers != ~std::uint32_t{0})
                {
                    text += "collider.triggerLayers=" + std::to_string(collider->triggerLayers) + '\n';
                }
                if (collider->layer != 0)
                {
                    text += "collider.layer=" + std::to_string(collider->layer) + '\n';
                }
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
                if (light->castsShadow)
                {
                    text += k_pointShadowKey;
                    text += "=true\n";
                }
            }
            if (const auto &light = object.directionalLight)
            {
                append_values(text, "directionalLight.color", light->color.x, light->color.y, light->color.z);
                append_values(text, "directionalLight.intensity", light->intensity);
                if (light->castsShadow)
                {
                    text += k_directionalShadowKey;
                    text += "=true\n";
                }
            }
            if (const auto &light = object.spotLight)
            {
                append_values(text, "spotLight.color", light->color.x, light->color.y, light->color.z);
                append_values(text, "spotLight.intensity", light->intensity);
                append_values(text, "spotLight.range", light->range);
                append_values(text, "spotLight.innerAngleDegrees", light->innerAngleDegrees);
                append_values(text, "spotLight.outerAngleDegrees", light->outerAngleDegrees);
                if (light->castsShadow)
                {
                    text += k_spotShadowKey;
                    text += "=true\n";
                }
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
                if (const auto &s = audio->settings; s != AudioSourceSettings{})
                {
                    append_values(text, "audio.settings", static_cast<float>(s.bus), float(s.isSpatial),
                                  float(s.isListener), s.minDistance, s.maxDistance, s.directivity, s.rolloff);
                }
            }
            if (const auto &effect = object.effect)
            {
                if (!effect->effectAssetId.empty())
                {
                    text += "effect.assetId=" + effect->effectAssetId + '\n';
                }
                text += effect->playOnStart ? "effect.playOnStart=true\n" : "effect.playOnStart=false\n";
            }
            if (const auto &line = object.line)
            {
                append_values(text, "line.renderer", line->start.x, line->start.y, line->start.z, line->end.x,
                              line->end.y, line->end.z, line->color.x, line->color.y, line->color.z, line->color.w);
            }
            if (object.spline)
            {
                append_spline(text, *object.spline);
            }
            if (const auto &nav = object.navigation)
            {
                append_values(text, "navigation.settings", static_cast<float>(nav->role), nav->halfExtents.x,
                              nav->halfExtents.y, nav->halfExtents.z, nav->radius, nav->height, nav->maxStep,
                              nav->maxSlope, nav->speed, nav->moveOnStart ? 1.0f : 0.0f, nav->destination.x,
                              nav->destination.y, nav->destination.z);
                if (has_navigation_options(object))
                {
                    text += "navigation.options=" + std::to_string(nav->connectionGroup) + "," +
                            std::to_string(static_cast<unsigned>(nav->source)) + "," +
                            std::to_string(static_cast<unsigned>(nav->linkKind)) + "," +
                            (nav->bidirectional ? "1," : "0,") + (nav->isEnabled ? "1\n" : "0\n");
                }
            }
            if (const auto &ui = object.gameUi)
            {
                append_values(text, "ui.element", static_cast<float>(ui->kind), static_cast<float>(ui->childLayout),
                              ui->anchor[0], ui->anchor[1], ui->offset[0], ui->offset[1], ui->size[0], ui->size[1],
                              ui->spacing, ui->initialValue);
                if (!ui->text.empty())
                {
                    text += "ui.text=" + ui->text + '\n';
                }
                if (!ui->textureAssetId.empty())
                {
                    text += "ui.textureAssetId=" + ui->textureAssetId + '\n';
                }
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

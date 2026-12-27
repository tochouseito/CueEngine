#include <Scene/Scene.h>

#include <cstdio>
#include <limits>
#include <string>
#include <utility>

#include <Foundation/BuiltinAssetId.h>
#include <Scene/Prefab.h>

#include "SceneFixtures.h"

#define CUE_SCRIPT_SCENE_CHECK(...)                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Script Scene test line %d: %s\n", __LINE__, #__VA_ARGS__);                           \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 表示名の変更と項目追加は旧 Scene を受理し、衝突する変更では保存値を保全する
int test_schema_evolution(cue::SceneDescriptor a_scene)
{
    using namespace cue;
    auto &saved = a_scene.objects.front().scripts.front();
    const ScriptTypeDescriptor current{saved.typeId, "Rotate Cube", saved.schemaVersion + 1,
                                       {{"speed", "Rotation speed", ScriptPropertyKind::Number, 90, false},
                                        {"clockwise", "Clockwise", ScriptPropertyKind::Boolean, 0, false},
                                        {"reverse", "Reverse", ScriptPropertyKind::Boolean, 0, false}}};
    const auto original = saved;
    const ScriptPropertyValue reverse{"reverse", ScriptPropertyKind::Boolean, 0, true};
    CUE_SCRIPT_SCENE_CHECK(validate_script_binding(saved, current).has_value() && saved == original);
    auto changedKind = current;
    changedKind.properties[0].kind = ScriptPropertyKind::Boolean;
    const auto kind = apply_script_property_edit(saved, changedKind, reverse);
    CUE_SCRIPT_SCENE_CHECK(!kind.has_value() && kind.try_error()->operation == "Script.property_kind_changed:speed" &&
                           saved == original);
    auto removed = current;
    removed.properties.erase(removed.properties.begin());
    const auto missing = apply_script_property_edit(saved, removed, reverse);
    CUE_SCRIPT_SCENE_CHECK(!missing.has_value() && missing.try_error()->operation == "Script.property_removed:speed" &&
                           saved == original);
    auto future = original;
    future.schemaVersion = current.schemaVersion + 1;
    CUE_SCRIPT_SCENE_CHECK(!validate_script_binding(future, current).has_value());
    CUE_SCRIPT_SCENE_CHECK(apply_script_property_edit(saved, current, reverse).has_value());
    CUE_SCRIPT_SCENE_CHECK(saved.schemaVersion == current.schemaVersion && saved.properties.size() == 3 &&
                           saved.properties[0] == original.properties[0] &&
                           saved.properties[1] == original.properties[1] && saved.properties[2] == reverse);
    auto updated = Scene::create(std::move(a_scene));
    CUE_SCRIPT_SCENE_CHECK(updated.has_value());
    auto text = updated.try_value()->serialize();
    CUE_SCRIPT_SCENE_CHECK(text.has_value());
    auto reloaded = Scene::parse(*text.try_value());
    CUE_SCRIPT_SCENE_CHECK(reloaded.has_value());
    CUE_SCRIPT_SCENE_CHECK(reloaded.try_value()->descriptor().objects.front().scripts.front() ==
                           updated.try_value()->descriptor().objects.front().scripts.front());
    return 0;
}

/// @brief 追加 Property が旧 Scene の構造を保持して v5 へ移行し、保存・再読込できることを確認する
int test_extended_properties(cue::SceneDescriptor a_scene)
{
    using namespace cue;
    const auto objectId = a_scene.objects.front().objectId;
    const auto sceneId = a_scene.sceneId;
    auto &properties = a_scene.objects.front().scripts.front().properties;
    properties.push_back({"caption", ScriptPropertyKind::String, 0, false, "  色:赤=blue  "});
    properties.push_back({"mode", ScriptPropertyKind::Enum, 0, false, "forward"});
    properties.push_back({"direction", ScriptPropertyKind::Vector2, 0, false, {}, {1.25f, -2.5f}});
    properties.push_back({"offset", ScriptPropertyKind::Vector3, 0, false, {}, {0.1f, 0, -5}});
    properties.push_back({"color", ScriptPropertyKind::Vector4, 0, false, {}, {0.1f, 0, 0.5f, 1}});
    properties.push_back({"scene", ScriptPropertyKind::Scene, 0, false, sceneId});
    properties.push_back({"prefab", ScriptPropertyKind::Prefab, 0, false, {}});
    properties.push_back({"asset", ScriptPropertyKind::Asset, 0, false, "cue://engine/mesh/cube"});
    properties.push_back({"object", ScriptPropertyKind::Object, 0, false, objectId});
    const auto expected = properties;
    auto updated = Scene::create(std::move(a_scene));
    CUE_SCRIPT_SCENE_CHECK(updated.has_value());
    auto text = updated.try_value()->serialize();
    CUE_SCRIPT_SCENE_CHECK(text.has_value() && text.try_value()->starts_with("formatVersion=5\n"));
    auto parsed = Scene::parse(*text.try_value());
    CUE_SCRIPT_SCENE_CHECK(parsed.has_value() && parsed.try_value()->descriptor().objects.front().scripts.front().properties == expected);
    text.try_value()->replace(14, 1, "4");
    CUE_SCRIPT_SCENE_CHECK(!Scene::parse(*text.try_value()).has_value());
    return 0;
}

/// @brief 保存値の組み込み Mesh を、型が判明した時点で汎用 Asset または Model にだけ許可する
int test_builtin_references()
{
    using namespace cue;
    ScriptDescriptor script{"3ce1feb2-e711-4ca3-9698-2b32e0d9637c", "game.Model"};
    script.properties.push_back({"mesh", ScriptPropertyKind::Asset, 0, false, std::string(k_cubeMeshId)});
    ScriptTypeDescriptor type{script.typeId, "Model", 1, {{"mesh", "Mesh", ScriptPropertyKind::Asset}}};
    auto &property = type.properties.front();
    for (const auto kind : {ScriptAssetKind::Any, ScriptAssetKind::Model, ScriptAssetKind::Material,
                            ScriptAssetKind::Texture, ScriptAssetKind::Audio, ScriptAssetKind::ItemsTable})
    {
        property.assetKind = kind;
        property.defaultText = k_cubeMeshId;
        const bool acceptsMesh = kind == ScriptAssetKind::Any || kind == ScriptAssetKind::Model;
        CUE_SCRIPT_SCENE_CHECK(validate_script_type(type).has_value() == acceptsMesh);
        property.defaultText.clear();
        CUE_SCRIPT_SCENE_CHECK(validate_script_type(type).has_value());
        const auto bound = validate_script_binding(script, type);
        CUE_SCRIPT_SCENE_CHECK(bound.has_value() == acceptsMesh);
        if (!acceptsMesh)
        {
            CUE_SCRIPT_SCENE_CHECK(bound.try_error()->operation ==
                                   "Script.asset_kind_mismatch:mesh:cue://engine/mesh/cube");
        }
    }
    return 0;
}

/// @brief 同一の定義から Inspector・保存・実行の値を組み立て、Scene と Prefab の ID を保つ
int test_reflection(cue::SceneDescriptor a_scene)
{
    using namespace cue;
    auto &script = a_scene.objects.front().scripts.front();
    const auto before = script;
    ScriptTypeDescriptor type{script.typeId, "Fixture", script.schemaVersion + 1, {}};
    auto &fields = type.properties;
    fields.push_back({"direction", "Direction", ScriptPropertyKind::Enum});
    fields.back().options = {{"left", "Left"}, {"right", "Right"}};
    fields.back().defaultText = "left";
    fields.push_back({"target", "Target", ScriptPropertyKind::Object});
    fields.push_back({"mesh", "Mesh", ScriptPropertyKind::Asset});
    fields.back().assetKind = ScriptAssetKind::Model;
    fields.push_back({"speed", "Speed", ScriptPropertyKind::Number, 90});
    fields.push_back({"clockwise", "Clockwise", ScriptPropertyKind::Boolean, 0, false, {false, true}});
    fields.push_back({"scratch", "Scratch", ScriptPropertyKind::Number, 7, false, {true, false}});
    CUE_SCRIPT_SCENE_CHECK(validate_script_type(type).has_value());
    CUE_SCRIPT_SCENE_CHECK(fields[1].metadata().reference == PropertyReferenceKind::Object &&
                           fields[2].metadata().reference == PropertyReferenceKind::Asset);
    CUE_SCRIPT_SCENE_CHECK(!script_property_accepts(fields[1], {"different", ScriptPropertyKind::Object}));
    const auto unknown = resolve_script_descriptor(script, nullptr, ScriptPropertyScope::All);
    CUE_SCRIPT_SCENE_CHECK(!unknown.has_value() &&
                           unknown.try_error()->operation == "Script.type_missing:" + script.typeId);
    auto future = script;
    future.schemaVersion = type.schemaVersion + 1;
    const auto rejected = resolve_script_descriptor(future, &type, ScriptPropertyScope::All);
    CUE_SCRIPT_SCENE_CHECK(!rejected.has_value() &&
                           rejected.try_error()->operation.starts_with("Script.schema_mismatch:"));
    const auto resolved = resolve_script_descriptor(script, &type, ScriptPropertyScope::All);
    CUE_SCRIPT_SCENE_CHECK(resolved.has_value() && script == before);
    const auto &values = resolved.try_value()->properties;
    CUE_SCRIPT_SCENE_CHECK(values.size() == 6 && values[0].text == "left" && values[1].text.empty() &&
                           values[3] == before.properties[0] && values[4] == before.properties[1] && values[5].number == 7);
    const auto editable = resolve_script_descriptor(script, &type, ScriptPropertyScope::Editable);
    CUE_SCRIPT_SCENE_CHECK(editable.has_value() && editable.try_value()->properties.size() == 4 &&
                           editable.try_value()->properties.back().propertyId == "speed");

    // Inspector の編集確定と同じ経路を使う。列挙値は表示ラベルでなく永続 ID を保存する
    CUE_SCRIPT_SCENE_CHECK(!apply_script_property_edit(script, type, fields[4].default_value()).has_value());
    CUE_SCRIPT_SCENE_CHECK(!apply_script_property_edit(script, type, fields[5].default_value()).has_value());
    CUE_SCRIPT_SCENE_CHECK(!apply_script_property_edit(
        script, type, {"direction", ScriptPropertyKind::Enum, 0, false, "Right"}).has_value() && script == before);
    CUE_SCRIPT_SCENE_CHECK(apply_script_property_edit(script, type, {"speed", ScriptPropertyKind::Number, 23}).has_value());
    CUE_SCRIPT_SCENE_CHECK(apply_script_property_edit(
        script, type, {"direction", ScriptPropertyKind::Enum, 0, false, "right"}).has_value());
    CUE_SCRIPT_SCENE_CHECK(apply_script_property_edit(
        script, type, {"target", ScriptPropertyKind::Object, 0, false, a_scene.objects.front().objectId}).has_value());
    CUE_SCRIPT_SCENE_CHECK(apply_script_property_edit(
        script, type, {"mesh", ScriptPropertyKind::Asset, 0, false, std::string(k_cubeMeshId)}).has_value());
    auto saved = resolve_script_descriptor(script, &type, ScriptPropertyScope::Persistent);
    CUE_SCRIPT_SCENE_CHECK(saved.has_value() && saved.try_value()->properties.size() == 5);
    script = saved.take_value();
    CUE_SCRIPT_SCENE_CHECK(script.instanceId == before.instanceId && script.typeId == before.typeId &&
                           script.isEnabled == before.isEnabled && script.schemaVersion == type.schemaVersion);
    const auto scene = Scene::create(a_scene);
    const auto prefab = Prefab::create(a_scene);
    CUE_SCRIPT_SCENE_CHECK(scene.has_value() && prefab.has_value());
    const auto sceneText = scene.try_value()->serialize();
    const auto prefabText = prefab.try_value()->serialize();
    CUE_SCRIPT_SCENE_CHECK(sceneText.has_value() && prefabText.has_value());
    const auto sceneAgain = Scene::parse(*sceneText.try_value());
    const auto prefabAgain = Prefab::parse(*prefabText.try_value());
    CUE_SCRIPT_SCENE_CHECK(sceneAgain.has_value() && prefabAgain.has_value());
    for (const Scene *source : {sceneAgain.try_value(), &prefabAgain.try_value()->objects()})
    {
        const auto &loaded = source->descriptor().objects.front().scripts.front();
        CUE_SCRIPT_SCENE_CHECK(loaded == script);
        const auto play = resolve_script_descriptor(loaded, &type, ScriptPropertyScope::All);
        CUE_SCRIPT_SCENE_CHECK(play.has_value() && play.try_value()->properties.size() == 6);
        const auto &playValues = play.try_value()->properties;
        CUE_SCRIPT_SCENE_CHECK(playValues[0].text == "right" && playValues[1].text == a_scene.objects.front().objectId &&
                               playValues[2].text == k_cubeMeshId && playValues[3].number == 23 &&
                               playValues[5].number == 7 && loaded == script);
    }
    return 0;
}

/// @brief 未解決 Script の保存、v1 互換、v2 の厳密な構文・数値検証を確認する
int main()
{
    using namespace cue;
    auto original = Scene::parse(tests::k_sceneText);
    CUE_SCRIPT_SCENE_CHECK(original.has_value() && original.try_value()->descriptor().formatVersion == 1);
    auto descriptor = original.try_value()->descriptor();
    ScriptDescriptor script;
    script.instanceId = "3ce1feb2-e711-4ca3-9698-2b32e0d9637c";
    script.typeId = "missing.RotateCube";
    script.schemaVersion = 7;
    script.isEnabled = false;
    script.properties.push_back({"speed", ScriptPropertyKind::Number, 1.2345678901234567, false});
    script.properties.push_back({"clockwise", ScriptPropertyKind::Boolean, 0, true});
    descriptor.objects.front().scripts.push_back(script);
    script.instanceId = "684f8846-e5ba-45d9-90be-7cbf6f3810be";
    script.properties.front().number = std::numeric_limits<double>::min();
    descriptor.objects.front().scripts.push_back(script);
    auto created = Scene::create(descriptor);
    CUE_SCRIPT_SCENE_CHECK(created.has_value() && created.try_value()->descriptor().formatVersion == 2);
    auto text = created.try_value()->serialize();
    CUE_SCRIPT_SCENE_CHECK(text.has_value() && text.try_value()->starts_with("formatVersion=2\n"));
    auto parsed = Scene::parse(*text.try_value());
    CUE_SCRIPT_SCENE_CHECK(parsed.has_value());
    const auto &scripts = parsed.try_value()->descriptor().objects.front().scripts;
    CUE_SCRIPT_SCENE_CHECK(scripts.size() == 2 && scripts.front().typeId == "missing.RotateCube" &&
                           scripts.front().schemaVersion == 7 && !scripts.front().isEnabled);
    CUE_SCRIPT_SCENE_CHECK(scripts.front().properties.size() == 2 &&
                           scripts.front().properties.front().number == 1.2345678901234567 &&
                           scripts.front().properties.back().boolean &&
                           scripts.back().properties.front().number == std::numeric_limits<double>::min());
    auto again = parsed.try_value()->serialize();
    CUE_SCRIPT_SCENE_CHECK(again.has_value() && *again.try_value() == *text.try_value());
    CUE_SCRIPT_SCENE_CHECK(test_schema_evolution(parsed.try_value()->descriptor()) == 0);
    CUE_SCRIPT_SCENE_CHECK(test_reflection(parsed.try_value()->descriptor()) == 0);
    CUE_SCRIPT_SCENE_CHECK(test_extended_properties(parsed.try_value()->descriptor()) == 0);
    CUE_SCRIPT_SCENE_CHECK(test_builtin_references() == 0);

    // v1 は既存の内容を読み続けるが、Script のある新しい形式を誤って受け入れない
    auto oldVersion = *text.try_value();
    oldVersion.replace(0, std::string("formatVersion=2").size(), "formatVersion=1");
    CUE_SCRIPT_SCENE_CHECK(!Scene::parse(oldVersion).has_value());
    const std::string prefix = "script.3ce1feb2-e711-4ca3-9698-2b32e0d9637c.";
    for (const auto &suffix :
         {"typeId=missing.RotateCube\n", "enabled=true\n", "schemaVersion=7\n", "property.speed=number:1\n",
          "property.empty=number:nan\n", "property.empty=number:1e999\n", "property.empty=number:1x\n",
          "property.empty=boolean:yes\n", "unknown=value\n"})
    {
        CUE_SCRIPT_SCENE_CHECK(!Scene::parse(*text.try_value() + prefix + suffix).has_value());
    }
    auto requiredMissing = *text.try_value();
    const std::string enabled = prefix + "enabled=false\n";
    requiredMissing.erase(requiredMissing.find(enabled), enabled.size());
    CUE_SCRIPT_SCENE_CHECK(!Scene::parse(requiredMissing).has_value());

    descriptor.objects.front().scripts.push_back(descriptor.objects.front().scripts.front());
    CUE_SCRIPT_SCENE_CHECK(!Scene::create(descriptor).has_value());
    descriptor.objects.front().scripts.pop_back();
    descriptor.objects.front().scripts.front().properties.front().number = std::numeric_limits<double>::infinity();
    CUE_SCRIPT_SCENE_CHECK(!Scene::create(descriptor).has_value());
    return 0;
}

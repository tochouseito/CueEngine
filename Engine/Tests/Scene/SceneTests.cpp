#include <Scene/Scene.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <string_view>

#include <Foundation/Uuid.h>
#include <Scene/AnimationControllerFormat.h>
#include <Scene/Prefab.h>
#include <Scene/TransformMetadata.h>

#include "SceneFixtures.h"

namespace
{
/// @brief 記号と日本語名、全種のパラメーター、2D 点、遷移条件を含む再利用定義を用意する
cue::AnimationController controller_fixture()
{
    using enum cue::AnimationParameterKind;
    using enum cue::AnimationComparison;
    cue::AnimationController controller{"57af5a64-931a-48ae-aaae-c7e3bc5ddaab", "移動, 基本: v1=テスト"};
    controller.entry = 1;
    controller.parameters = {{"横", Float, -0.25}, {"前進", Float, 0.26}, {"Index", Int, 2147483647.0},
                             {"Active", Bool, 1.0}, {"Action", Trigger, 0.0}};
    controller.states = {{"待機"}, {"走る", 1, 1.35f, false, 0, 1, {{1, 0, 0}, {2, 0, 1}, {3, 1, 0}}}};
    controller.transitions = {{0, 1, 0.125f, -2, false, 0.75f,
                               {{1, GreaterEqual, 0.5}, {2, NotEqual, -2147483648.0}, {3, Equal, 1}, {4, Equal, 1}}},
                              {1, 0, 0.1f, 4, true, -1.0f, {{1, Less, 0.25}}}};
    return controller;
}

/// @brief 単体形式の精度、入力制限、途中切断、参照違反を確認する
int test_animation_controller_format()
{
    auto controller = controller_fixture();
    const auto data = cue::serialize_animation_controller(controller);
    if (!data.has_value() || data.try_value()->find('\n') != std::string::npos)
    {
        return __LINE__;
    }
    const auto &text = *data.try_value();
    auto parsed = cue::parse_animation_controller("\xef\xbb\xbf" + text + "\r\n");
    if (!parsed.has_value() || *parsed.try_value() != controller ||
        cue::parse_animation_controller(text + ",").has_value() ||
        cue::parse_animation_controller(text + "\nEXTRA").has_value() ||
        cue::parse_animation_controller(text.substr(0, text.rfind(','))).has_value() ||
        cue::parse_animation_controller(std::string(cue::k_maxAnimationControllerBytes + 1, 'A')).has_value())
    {
        return __LINE__;
    }
    auto detached = controller;
    detached.transitions[0].conditions[0].parameter = 12;
    controller.states[1].points[2] = controller.states[1].points[0];
    if (cue::serialize_animation_controller(detached).has_value() ||
        cue::serialize_animation_controller(controller).has_value())
    {
        return __LINE__;
    }
    return 0;
}

/// @brief 再読込後も共有定義と Object 別の再生・マーカー・Layer・IK 設定を区別する
bool has_shared_controller(const cue::Scene &a_scene)
{
    const auto &objects = a_scene.descriptor().objects;
    if (objects.size() != 2 || !objects[0].mesh || !objects[1].mesh)
    {
        return false;
    }
    const auto &first = *objects[0].mesh;
    const auto &second = *objects[1].mesh;
    return first.controller && first.controller == second.controller && *first.controller == controller_fixture() &&
           first.animation && first.animation->layers && first.animation->layers->size() == 1 &&
           first.animation->layers->front().isAdditive && first.animation->layers->front().mask.size() == 2 &&
           first.animation->rig && first.animation->rig->rootMotion == 0 && first.animation->rig->ankles &&
           first.animationMarkers.size() == 1 && !second.animation && second.animationMarkers.empty();
}

/// @brief 同じ内容を別々にロードしても重複して書き出さず、前方参照を解決する
int test_shared_animation_controller()
{
    cue::SceneDescriptor descriptor{1, "8d94c2b1-9b6a-435c-ade7-c01f473c3951", "Controller"};
    for (const auto id : {"9a00d731-7759-424c-9ade-fd086d624551", "4b33e706-b47f-4867-9776-0c3cca6b2fa2"})
    {
        auto &object = descriptor.objects.emplace_back();
        object.objectId = id;
        object.name = "Character";
        auto &mesh = object.mesh.emplace();
        mesh.assetId = "d2df3714-e31d-4b90-b779-b39c23f550cb";
        mesh.controller = std::make_shared<const cue::AnimationController>(controller_fixture());
    }
    auto &first = *descriptor.objects.front().mesh;
    auto &animation = first.animation.emplace();
    animation.layers = std::make_shared<const cue::AnimationLayers>(
        cue::AnimationLayers{{2, 0.25f, 1.0f, 0.75f, false, true, {0.0f, 1.0f}}});
    cue::AnimationRig rig;
    rig.rootMotion = 0;
    rig.ankles = std::array<std::uint16_t, 2>{3, 6};
    animation.rig = std::make_shared<const cue::AnimationRig>(rig);
    first.animationMarkers = {{1, 0.5f, 4}};
    const auto scene = cue::Scene::create(descriptor);
    const auto prefab = cue::Prefab::create(descriptor);
    if (!scene.has_value() || !prefab.has_value() || !has_shared_controller(*scene.try_value()))
    {
        return __LINE__;
    }
    const auto sceneFile = scene.try_value()->serialize();
    const auto prefabFile = prefab.try_value()->serialize();
    if (!sceneFile.has_value() || !sceneFile.try_value()->starts_with("formatVersion=25\n") ||
        !prefabFile.has_value() || !prefabFile.try_value()->starts_with("prefabVersion=18\n"))
    {
        return __LINE__;
    }
    auto text = *sceneFile.try_value();
    const auto offset = text.find("mesh.controller=");
    const auto loaded = cue::Scene::parse(text);
    const auto restored = cue::Prefab::parse(*prefabFile.try_value());
    if (offset == std::string::npos || offset != text.rfind("mesh.controller=") ||
        !loaded.has_value() || !has_shared_controller(*loaded.try_value()) || !restored.has_value() ||
        !has_shared_controller(restored.try_value()->objects()))
    {
        return __LINE__;
    }
    auto legacy = text;
    legacy.replace(legacy.find("25"), 2, "24");
    auto legacyPrefab = *prefabFile.try_value();
    legacyPrefab.replace(legacyPrefab.find("18"), 2, "17");
    const auto line = text.substr(offset, text.find('\n', offset) - offset + 1);
    if (cue::Scene::parse(legacy).has_value() || cue::Prefab::parse(legacyPrefab).has_value() ||
        cue::Scene::parse(text + line).has_value())
    {
        return __LINE__;
    }
    text.erase(offset, line.size());
    const auto forward = cue::Scene::parse(text + line);
    if (cue::Scene::parse(text).has_value() || !forward.has_value() || !has_shared_controller(*forward.try_value()))
    {
        return __LINE__;
    }
    first.locomotion.emplace();
    if (cue::Scene::create(descriptor).has_value())
    {
        return __LINE__;
    }
    first.locomotion.reset();
    auto changed = controller_fixture();
    changed.transitions.front().priority = 5;
    first.controller = std::make_shared<const cue::AnimationController>(changed);
    if (cue::Scene::create(descriptor).has_value())
    {
        return __LINE__;
    }
    return 0;
}

/// @brief 保存 Field の識別子・値の種別・既定値が定義から取得できることを確認する
int test_transform_metadata()
{
    using namespace cue;
    const auto &position = k_transformFields[0];
    const auto &rotation = k_transformFields[1];
    const auto &scale = k_transformFields[2];
    if (k_transformType.typeId != "cue.Transform" || k_transformType.schemaVersion != 1 ||
        position.property.id != "transform.position" || rotation.property.id != "transform.rotation" ||
        scale.property.id != "transform.scale" || position.property.kind != PropertyValueKind::Vector3 ||
        rotation.property.kind != PropertyValueKind::Quaternion || scale.property.kind != PropertyValueKind::Vector3 ||
        std::get<math::float3>(position.default_value()) != math::float3{} ||
        std::get<math::floatQuaternion>(rotation.default_value()) != math::floatQuaternion{} ||
        std::get<math::float3>(scale.default_value()) != math::float3{1, 1, 1})
    {
        return __LINE__;
    }
    math::floatTransform transform;
    if (rotation.write(transform, math::float3{1, 2, 3}) || transform.rotation != math::floatQuaternion{} ||
        !position.write(transform, math::float3{1, 2, 3}) ||
        position.read(transform) != transformFieldValue{math::float3{1, 2, 3}})
    {
        return __LINE__;
    }
    return 0;
}

/// @brief 値の独立性、Serialize の完全復元、各 Component の任意性を確認する
int test_values()
{
    std::string text(cue::tests::k_sceneText);
    auto parsed = cue::Scene::parse(text);
    if (!parsed.has_value())
        return __LINE__;
    text.clear();
    const auto &descriptor = parsed.try_value()->descriptor();
    if (descriptor.objects.size() != 1 || descriptor.objects[0].objectId != cue::tests::k_cubeId ||
        descriptor.objects[0].transform->position != cue::math::float3{1, 2, 3})
        return __LINE__;
    auto serialized = parsed.try_value()->serialize();
    if (!serialized.has_value())
        return __LINE__;
    auto roundTrip = cue::Scene::parse(*serialized.try_value());
    if (!roundTrip.has_value() ||
        roundTrip.try_value()->descriptor().objects[0].transform->scale != cue::math::float3{2, 3, 4})
        return __LINE__;
    auto values = descriptor;
    values.objects[0].name = "回転 Cube=1 #表示";
    values.objects[0].transform->position = {1.2345678f, (std::numeric_limits<float>::min)(), -123456.75f};
    values.objects[0].isActive = false;
    auto owned = cue::Scene::create(values);
    if (!owned.has_value())
        return __LINE__;
    auto encoded = owned.try_value()->serialize();
    if (!encoded.has_value())
        return __LINE__;
    auto decoded = cue::Scene::parse(*encoded.try_value());
    if (!decoded.has_value() ||
        decoded.try_value()->descriptor().objects[0].transform->position != values.objects[0].transform->position ||
        decoded.try_value()->descriptor().objects[0].name != values.objects[0].name ||
        decoded.try_value()->descriptor().objects[0].isActive)
        return __LINE__;
    values.objects[0].transform.reset();
    auto plain = cue::Scene::create(values);
    if (!plain.has_value())
        return __LINE__;
    auto plainText = plain.try_value()->serialize();
    if (!plainText.has_value() || plainText.try_value()->find("transform.position=0,0,0") == std::string::npos ||
        plainText.try_value()->find("transform.rotation=0,0,0,1") == std::string::npos ||
        plainText.try_value()->find("transform.scale=1,1,1") == std::string::npos)
        return __LINE__;
    auto legacy = cue::Scene::parse(cue::tests::scene_replaced(
        "transform.position=1,2,3\ntransform.rotation=0,0,0,1\ntransform.scale=2,3,4\n", ""));
    if (!legacy.has_value() || !legacy.try_value()->descriptor().objects[0].transform ||
        legacy.try_value()->descriptor().objects[0].transform->position != cue::math::float3{})
    {
        return __LINE__;
    }
    values.objects.clear();
    return cue::Scene::create(std::move(values)).has_value() ? 0 : __LINE__;
}

/// @brief 物理設定の追加で保存形式を更新し、旧形式と破損値の誤読を防ぐ
int test_physics_values()
{
    using namespace cue;
    auto original = Scene::parse(tests::k_sceneText);
    if (!original.has_value() || original.try_value()->descriptor().objects.front().collider)
    {
        return __LINE__;
    }
    auto descriptor = original.try_value()->descriptor();
    auto &object = descriptor.objects.front();
    object.collider = SceneColliderDescriptor{SceneColliderShape::Capsule, {2.5f, 1.5f, 0.125f},
                                              {0.25f, 0.75f, -0.5f}, 0.625f, 0.75f, true};
    object.rigidBody = SceneRigidBodyDescriptor{SceneRigidBodyMotion::Kinematic, 2.5f, false};
    const auto created = Scene::create(descriptor);
    if (!created.has_value() || created.try_value()->descriptor().formatVersion != 6)
    {
        return __LINE__;
    }
    auto serialized = created.try_value()->serialize();
    if (!serialized.has_value() || !serialized.try_value()->starts_with("formatVersion=6\n"))
    {
        return __LINE__;
    }
    const auto roundTrip = Scene::parse(*serialized.try_value());
    if (!roundTrip.has_value() || roundTrip.try_value()->descriptor().objects.front().collider != object.collider ||
        roundTrip.try_value()->descriptor().objects.front().rigidBody != object.rigidBody)
    {
        return __LINE__;
    }
    const auto invalid = [&](std::string_view a_field, std::string_view a_replacement)
    {
        auto text = *serialized.try_value();
        text.replace(text.find(a_field), a_field.size(), a_replacement);
        return Scene::parse(text).has_value();
    };
    if (invalid("formatVersion=6", "formatVersion=5") || invalid("collider.isTrigger=true\n", "") ||
        invalid("collider.radius=0.625", "collider.radius=0") || invalid("rigidBody.mass=2.5", "rigidBody.mass=-1"))
    {
        return __LINE__;
    }
    object.collider.reset();
    return Scene::create(std::move(descriptor)).has_value() ? __LINE__ : 0;
}

/// @brief 親の非一様拡縮と子の回転を合成し、選択した形状に使う寸法だけに下限を適用する
int test_collider_dimensions()
{
    using namespace cue;
    SceneDescriptor scene;
    scene.sceneId = "10000000-0000-4000-8000-000000000001";
    scene.name = "Collider dimensions";
    scene.objects.resize(2);
    auto &child = scene.objects.front();
    auto &parent = scene.objects.back();
    child.objectId = "10000000-0000-4000-8000-000000000002";
    child.name = "Child";
    parent.objectId = "10000000-0000-4000-8000-000000000003";
    parent.name = "Parent";
    auto &shape = child.collider.emplace();
    const auto rejects = [&](std::string_view a_field)
    {
        const auto result = Scene::create(scene);
        return !result.has_value() && result.try_error()->operation.find(a_field) != std::string::npos &&
               result.try_error()->operation.find(child.objectId) != std::string::npos;
    };
    shape.shape = SceneColliderShape::Sphere;
    shape.radius = 0.00001f;
    if (!rejects("collider.radius"))
    {
        return __LINE__;
    }
    shape.radius = 0.0001f;
    if (!Scene::create(scene).has_value())
    {
        return __LINE__;
    }
    child.parentObjectId = parent.objectId;
    parent.transform->scale = {0.5f, 0.5f, 0.5f};
    if (!rejects("collider.radius"))
    {
        return __LINE__;
    }
    parent.transform->scale = {1, -16, 1};
    shape.radius = 0.00001f;
    if (!Scene::create(scene).has_value())
    {
        return __LINE__;
    }
    shape.shape = SceneColliderShape::Capsule;
    if (!rejects("collider.radius"))
    {
        return __LINE__;
    }
    shape.radius = 0.0001f;
    shape.halfHeight = 0.00001f;
    if (!Scene::create(scene).has_value())
    {
        return __LINE__;
    }
    parent.transform->scale = {1, 1, 16};
    if (!rejects("collider.halfHeight"))
    {
        return __LINE__;
    }
    shape.shape = SceneColliderShape::Box;
    shape.halfExtents.x = 0.00001f;
    parent.transform->scale = {1, 16, 1};
    if (!rejects("collider.halfExtents.x"))
    {
        return __LINE__;
    }
    child.transform->rotation = {0, 0, 0.70710678f, 0.70710678f};
    if (!Scene::create(scene).has_value())
    {
        return __LINE__;
    }
    shape.shape = SceneColliderShape::Box2D;
    shape.halfExtents.z = 0.00001f;
    if (!rejects("collider.halfExtents.z"))
    {
        return __LINE__;
    }
    shape.shape = SceneColliderShape::Mesh;
    child.mesh.emplace();
    return Scene::create(scene).has_value() ? 0 : __LINE__;
}

/// @brief 未対応形式・未知 Component・重複・非有限値を部分データとして公開しない
int test_invalid_data()
{
    using cue::tests::scene_replaced;
    for (const auto &text :
         {std::string{}, scene_replaced("formatVersion=1", "formatVersion=65535"),
          scene_replaced("formatVersion=1", "formatVersion=7") + "prefab.sourceId=bad\n",
          std::string(cue::tests::k_sceneText) + "parent=9a00d731-7759-424c-9ade-fd086d624551\n",
          scene_replaced("sceneId=8d94c2b1-9b6a-435c-ade7-c01f473c3951", "sceneId=bad"),
          scene_replaced("name=Cube", "name="), scene_replaced("active=true", "active=yes"),
          scene_replaced("transform.position=1,2,3", "transform.position=1,2"),
          scene_replaced("transform.position=1,2,3", "transform.position=1,2,3,4"),
          scene_replaced("transform.position=1,2,3", "transform.position=nan,2,3"),
          scene_replaced("transform.position=1,2,3", "transform.position=1e99,2,3"),
          scene_replaced("transform.position=1,2,3", "transform.position=,2,3"),
          scene_replaced("transform.position=1,2,3", "transform.position=1x,2,3"),
          scene_replaced("transform.rotation=0,0,0,1", "transform.rotation=0,0,0,0"),
          scene_replaced("transform.scale=2,3,4", ""), scene_replaced("transform.scale=2,3,4", "mesh.asset=Unknown"),
          std::string(cue::tests::k_sceneText) + "transform.position=4,5,6\n",
          std::string(cue::tests::k_sceneText) + "transform.worldMatrix=1\n",
          std::string(cue::tests::k_sceneText) + "transform.dirty=true\n",
          scene_replaced("[object ", "[unknown "), std::string(cue::tests::k_sceneText) + "name=Duplicate\n",
          std::string(cue::tests::k_sceneText) + "\n[object 9a00d731-7759-424c-9ade-fd086d624551]\nname=Duplicate\n",
          std::string(cue::tests::k_sceneText) + "#\xff\n",
          std::string(cue::tests::k_sceneText) + std::string("#bad\0comment", 12)})
    {
        if (cue::Scene::parse(text).has_value())
            return __LINE__;
    }
    auto valid = cue::Scene::parse(cue::tests::k_sceneText);
    if (!valid.has_value())
        return __LINE__;
    auto duplicate = valid.try_value()->descriptor();
    duplicate.objects.push_back(duplicate.objects.front());
    if (cue::Scene::create(std::move(duplicate)).has_value())
        return __LINE__;
    return 0;
}

/// @brief 固定枠より多い Object を Scene 本文の予算内で保存・復元できることを確認する
int test_large_scene()
{
    constexpr std::size_t k_objectCount = 4097;
    auto seed = cue::Scene::parse(cue::tests::k_sceneText);
    if (!seed.has_value())
    {
        return __LINE__;
    }
    auto descriptor = seed.try_value()->descriptor();
    auto object = descriptor.objects.front();
    descriptor.objects.clear();
    descriptor.objects.reserve(k_objectCount);
    for (std::size_t index = 0; index < k_objectCount; ++index)
    {
        const auto sequence = std::to_string(index);
        object.objectId = "10000000-0000-4000-8000-" + std::string(12 - sequence.size(), '0') + sequence;
        descriptor.objects.push_back(object);
    }
    auto scene = cue::Scene::create(std::move(descriptor));
    if (!scene.has_value())
    {
        return __LINE__;
    }
    auto text = scene.try_value()->serialize();
    if (!text.has_value())
    {
        return __LINE__;
    }
    auto restored = cue::Scene::parse(*text.try_value());
    return restored.has_value() && restored.try_value()->descriptor().objects.size() == k_objectCount
        ? 0 : __LINE__;
}

/// @brief 旧 v28 で省略された設定と、種類ごとに保存する追加列の両方を検証する
int test_timeline_settings(cue::SceneDescriptor a_data, std::string_view a_original)
{
    using namespace cue;
    if (a_original.find("|切替\n") == std::string_view::npos || a_original.find("|編隊\n") == std::string_view::npos)
    {
        return __LINE__;
    }
    auto &events = a_data.timelines[0].tracks[0].events;
    auto &camera = events[0];
    camera.blendSeconds = 0.25;
    camera.shakeAmplitude = 0.125f;
    camera.shakeSeconds = 0.4;
    camera.shakeHz = 8;
    a_data.timelines[1].tracks[0].events[0].poolCapacity = 16;
    const std::string clip = "33500000-0000-4000-8000-000000000001";
    events.push_back({"33500000-0000-4000-8000-000000000002", "曲", TimelineEventKind::Audio, 0, 0.25, {}, clip});
    auto &music = events.back();
    music.isBgm = true;
    music.loopAudio = true;
    music.gain = 0.55f;
    events.push_back({"33500000-0000-4000-8000-000000000003", "単発", TimelineEventKind::Audio, 0, 0, {}, clip});
    events.push_back({"33500000-0000-4000-8000-000000000004", "効果音", TimelineEventKind::Audio, 0, 0, {}, clip});
    events.back().gain = 0.25f;
    const auto scene = Scene::create(a_data);
    if (!scene.has_value())
    {
        return __LINE__;
    }
    const auto saved = scene.try_value()->serialize();
    if (!saved.has_value() || saved.try_value()->find("|単発\n") == std::string::npos)
    {
        return __LINE__;
    }
    const auto restored = Scene::parse(*saved.try_value());
    if (!restored.has_value() || restored.try_value()->descriptor().timelines != a_data.timelines)
    {
        return __LINE__;
    }
    // 種別を変更した際の不要な設定を保存時に黙って失わない
    events[1].isBgm = true;
    if (Scene::create(a_data).has_value())
    {
        return __LINE__;
    }
    for (const auto &[value, invalid] :
         std::array<std::pair<std::string_view, std::string_view>, 10>{{{"|編隊|16", "|編隊|4097"},
                                                                        {"|編隊|16", "|編隊|-1"},
                                                                        {"|編隊|16", "|編隊|"},
                                                                        {"|切替|0.25", "|切替|-1"},
                                                                        {"|0.125|0.4|8", "|nan|0.4|8"},
                                                                        {"|0.125|0.4|8", "|0.125|0.4|0"},
                                                                        {"|曲|bgm|1", "|曲|bgm|2"},
                                                                        {"|効果音|sfx|0|0.25", "|効果音|sfx|0|1.1"},
                                                                        {"|単発\n", "|単発|other|1|0.4\n"},
                                                                        {"|到達\n", "|到達|16\n"}}})
    {
        auto broken = *saved.try_value();
        const auto offset = broken.find(value);
        if (offset == std::string::npos || Scene::parse(broken.replace(offset, value.size(), invalid)).has_value())
        {
            return __LINE__;
        }
    }
    return 0;
}

/// @brief 時間・距離は独立して保存し、マーカー移動時には発火点を引き直す
int test_timeline()
{
    using namespace cue;
    const auto base = Scene::parse(tests::k_sceneText);
    if (!base.has_value() || !base.try_value()->descriptor().timelines.empty())
    {
        return __LINE__;
    }
    auto data = base.try_value()->descriptor();
    const std::string pathId(tests::k_cubeId);
    const std::string cameraId = "33100000-0000-4000-8000-000000000001";
    auto &path = data.objects.front().spline.emplace();
    path.points = {{{0, 0, 0}}, {{10, 0, 0}}};
    path.motion.markers = {{"出口", 8}, {"入口", 2}};
    auto &camera = data.objects.emplace_back();
    camera.objectId = cameraId;
    camera.name = "Camera";
    camera.camera.emplace();
    const TimelineEvent cut{"33100000-0000-4000-8000-000000000002", "切替", TimelineEventKind::Camera, 0.1, 0.2};
    const TimelineEvent signal{"33100000-0000-4000-8000-000000000003", "到達", TimelineEventKind::Signal, 0.1};
    const TimelineEvent spawn{"33100000-0000-4000-8000-000000000004", "編隊", TimelineEventKind::SpawnPrefab,
                              0.125, 1.5, "入口", "33100000-0000-4000-8000-000000000005"};
    data.timelines = {
        {"33100000-0000-4000-8000-000000000006", "Intro", TimelineClock::Seconds, 0.3, {},
         {{"33100000-0000-4000-8000-000000000007", "Shot", cameraId, {cut, signal}}}},
        {"33100000-0000-4000-8000-000000000008", "Route", TimelineClock::Distance, 10, pathId,
         {{"33100000-0000-4000-8000-000000000009", "敵", pathId, {spawn}},
          {"33100000-0000-4000-8000-000000000010", "予備", {}, {}}}}};
    const auto first = Scene::create(data);
    if (!first.has_value() || first.try_value()->descriptor().formatVersion != 28 || Prefab::create(data).has_value())
    {
        return __LINE__;
    }
    const auto text = first.try_value()->serialize();
    if (!text.has_value())
    {
        return __LINE__;
    }
    auto restored = Scene::parse(*text.try_value());
    if (!restored.has_value() || restored.try_value()->descriptor().timelines != data.timelines)
    {
        return __LINE__;
    }
    if (const auto line = test_timeline_settings(data, *text.try_value()))
    {
        return line;
    }
    // 同位置のイベント順を維持し、参照元より後にある Object も ID で解決する
    auto &route = data.timelines.back();
    auto &motion = data.objects.front().spline->motion;
    const auto interval = route.resolve_interval(spawn, &motion);
    if (!interval.has_value() || *interval.try_value() != TimelineInterval{2.125, 3.625})
    {
        return __LINE__;
    }
    std::ranges::reverse(motion.markers);
    motion.markers.front().distance = 4;
    const auto moved = route.resolve_interval(spawn, &motion);
    data.objects[1].name = "Renamed";
    std::ranges::reverse(data.objects);
    std::ranges::reverse(route.tracks);
    if (!moved.has_value() || *moved.try_value() != TimelineInterval{4.125, 5.625} || !Scene::create(data).has_value())
    {
        return __LINE__;
    }
    const auto rejects = [&](auto a_change, std::string_view a_reason)
    {
        auto candidate = data;
        a_change(candidate);
        const auto result = Scene::create(std::move(candidate));
        return !result.has_value() && result.try_error()->operation.starts_with(a_reason);
    };
    if (!rejects([](auto &a_d) { a_d.objects[1].spline->motion.markers.clear(); }, "Scene.timeline.marker_missing") ||
        !rejects([](auto &a_d) { a_d.objects[1].spline.reset(); }, "Scene.timeline.spline_missing") ||
        !rejects([](auto &a_d) { a_d.objects.erase(a_d.objects.begin()); }, "Scene.timeline.target_missing") ||
        !rejects([](auto &a_d) { a_d.objects[0].camera.reset(); }, "Scene.timeline.camera_missing") ||
        !rejects([](auto &a_d) { a_d.timelines[0].tracks[0].events[0].marker = "入口"; }, "Scene.timeline.marker_clock") ||
        !rejects([](auto &a_d) { a_d.timelines[0].length = 0; }, "Scene.timeline.definition") ||
        !rejects([](auto &a_d) { a_d.timelines[1].length = 5; }, "Scene.timeline.interval") ||
        !rejects([](auto &a_d) { a_d.timelines[0].tracks[0].events[0].duration = -1; }, "Scene.timeline.interval") ||
        !rejects([](auto &a_d) { a_d.timelines[0].tracks[0].events[1].start = std::numeric_limits<double>::quiet_NaN(); },
                 "Scene.timeline.interval") ||
        !rejects([&](auto &a_d) { a_d.timelines[1].tracks[0].events.push_back(signal); }, "Scene.timeline.event"))
    {
        return __LINE__;
    }
    // 既存マーカーの float と Timeline の double の境界で同じ十進値の終端を取りこぼさない
    SplineMotion markers{false, {{"End", 0.1f}}};
    auto endpoint = spawn;
    endpoint.marker = "End";
    endpoint.start = 0;
    endpoint.duration = 0;
    route.length = 0.1;
    const auto point = route.resolve_interval(endpoint, &markers);
    if (!point.has_value() || *point.try_value() != TimelineInterval{0.1, 0.1})
    {
        return __LINE__;
    }
    route.length = 0.3;
    endpoint.duration = 0.2;
    if (!route.resolve_interval(endpoint, &markers).has_value())
    {
        return __LINE__;
    }
    endpoint.duration = 0.20001;
    if (route.resolve_interval(endpoint, &markers).has_value())
    {
        return __LINE__;
    }
    for (const auto &[key, replacement] : std::array<std::pair<std::string_view, std::string_view>, 5>{{
             {"formatVersion=28", "formatVersion=27"}, {"timeline=", "timeline.track="}, {"seconds", "frames"},
             {"|camera|", "|bad|"}, {"|0.1|", "|nan|"}}})
    {
        auto broken = *text.try_value();
        broken.replace(broken.find(key), key.size(), replacement);
        if (Scene::parse(broken).has_value())
        {
            return __LINE__;
        }
    }
    return 0;
}

/// @brief BOM / CRLF・Comment と Byte 上限・UUID の正規表記を確認する
int test_text_boundaries()
{
    std::string crlf = "\xef\xbb\xbf# Comment\r\n";
    for (const char value : cue::tests::k_sceneText)
        crlf += value == '\n' ? "\r\n" : std::string(1, value);
    if (!cue::Scene::parse(crlf).has_value())
        return __LINE__;
    std::string limit(cue::tests::k_sceneText);
    limit += '#';
    limit.resize(cue::Scene::k_maxFileBytes, 'x');
    if (!cue::Scene::parse(limit).has_value())
        return __LINE__;
    limit += 'x';
    if (cue::Scene::parse(limit).has_value() || cue::is_valid_uuid_text("00000000-0000-0000-0000-000000000000") ||
        cue::is_valid_uuid_text("9A00d731-7759-424c-9ade-fd086d624551"))
        return __LINE__;
    return 0;
}
} // namespace

/// @brief Scene の形式・値・Serialize を Platform Backend なしで検証する
int main()
{
    for (const auto test : {test_animation_controller_format, test_shared_animation_controller,
                            test_transform_metadata, test_values, test_physics_values, test_collider_dimensions,
                            test_invalid_data, test_large_scene, test_text_boundaries, test_timeline})
    {
        const auto result = test();
        if (result)
        {
            std::fprintf(stderr, "Scene test failed at line %d\n", result);
            return 1;
        }
    }
    return 0;
}

#include <SceneRuntime/GameUiLayout.h>
#include <SceneRuntime/RenderSceneExtraction.h>
#include <SceneRuntime/SceneInstantiation.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/AssetId.h>
#include <Assets/EffectAsset.h>
#include <Assets/PrefabData.h>
#include <Foundation/GameInput.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/PhysicsComponents.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Prefab.h>

#include "SceneFixtures.h"

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Scene render components line %d\n", __LINE__);                                       \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

/// @brief Camera / Mesh の Schema を復元し、Transform が省略された Object に単位姿勢を補う
bool verify_components()
{
    const std::string text =
        std::string(cue::tests::k_sceneText) +
        "camera.projection=perspective\ncamera.fovYRadians=1.04719755\ncamera.near=0.1\ncamera.far=1000\n"
        "mesh.assetId=cue://engine/mesh/cube\n";
    auto scene = cue::Scene::parse(text);
    CHECK(scene.has_value());
    const auto &object = scene.try_value()->descriptor().objects[0];
    CHECK(object.camera && object.mesh && object.camera->nearClip == 0.1f && object.mesh->assetId == cue::k_cubeMeshId);
    auto serialized = scene.try_value()->serialize();
    CHECK(serialized.has_value());
    auto decoded = cue::Scene::parse(*serialized.try_value());
    CHECK(decoded.has_value());
    const auto &restored = decoded.try_value()->descriptor().objects[0];
    CHECK(restored.camera && restored.mesh &&
          restored.camera->verticalFovRadians == object.camera->verticalFovRadians &&
          restored.camera->nearClip == object.camera->nearClip && restored.camera->farClip == object.camera->farClip &&
          restored.mesh->assetId == object.mesh->assetId);
    for (const auto &[from, to] :
         {std::pair{"perspective", "orthographic"}, std::pair{"camera.near=0.1", "camera.near=0"},
          std::pair{"camera.far=1000", "camera.far=0.01"},
          std::pair{"camera.fovYRadians=1.04719755", "camera.fovYRadians=nan"}, std::pair{"camera.far=1000", ""},
          std::pair{"mesh/cube", "mesh/missing"}})
    {
        std::string invalid(text);
        const auto position = invalid.find(from);
        CHECK(position != std::string::npos);
        invalid.replace(position, std::char_traits<char>::length(from), to);
        CHECK(!cue::Scene::parse(invalid).has_value());
    }
    auto noTransform = scene.try_value()->descriptor();
    noTransform.objects[0].transform.reset();
    auto completed = cue::Scene::create(std::move(noTransform));
    CHECK(completed.has_value() && completed.try_value()->descriptor().objects[0].transform);
    auto duplicate = text + "camera.near=1\n";
    CHECK(!cue::Scene::parse(duplicate).has_value());

    auto created = cue::World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    auto instance = cue::instantiate_scene(*completed.try_value(), *world);
    CHECK(instance.has_value() && world->initialize().has_value());
    auto entity = world->find_by_id(*instance.try_value(), cue::tests::k_cubeId);
    CHECK(entity.has_value());
    auto camera = world->get_component<cue::CameraComponent>(*entity.try_value());
    auto mesh = world->get_component<cue::MeshRendererComponent>(*entity.try_value());
    auto transform = world->get_component<cue::TransformComponent>(*entity.try_value());
    CHECK(camera.has_value() && mesh.has_value());
    CHECK(transform.has_value() && (*transform.try_value())->local().position == cue::math::float3{} &&
          (*transform.try_value())->local().scale == (cue::math::float3{1, 1, 1}));
    CHECK((*camera.try_value())->projection().nearClip == object.camera->nearClip &&
          (*mesh.try_value())->mesh_id() == cue::k_cubeMeshId);

    // 実行中の描画設定も保存値と同じ範囲で検証し、不正な変更では現行値を残す
    auto &view = **camera.try_value();
    CHECK(view.set_projection({0.75f, 0.2f, 100.0f}).has_value());
    CHECK(!view.set_projection({0.75f, 100.0f, 0.2f}).has_value() && view.projection().nearClip == 0.2f);
    auto &renderable = **mesh.try_value();
    const std::array color{0.25f, 0.5f, 1.0f, 1.0f};
    CHECK(renderable.set_base_color(color).has_value());
    CHECK(!renderable.set_base_color(std::array{1.0f, 0.0f, std::numeric_limits<float>::infinity(), 1.0f}).has_value());
    CHECK(renderable.base_color() == color);
    CHECK(renderable.set_base_color({}).has_value() && !renderable.base_color());
    constexpr std::string_view materialId = "5afc3054-baa7-4024-8c94-8464e5b1d843";
    CHECK(renderable.set_material_override(materialId).has_value());
    CHECK(!renderable.set_material_override("invalid").has_value() && renderable.material_override() == materialId);
    CHECK(renderable.set_material_override({}).has_value() && renderable.material_override().empty());
    CHECK(world->shutdown().has_value());

    // 同じ Mesh Key で Project の UUID を保存し、World でも ID を解決せず保持する
    constexpr std::string_view modelId = "d7fc8f3b-e293-4fc6-8659-84b1fa05efe7";
    std::string modelScene(text);
    modelScene.replace(modelScene.find(cue::k_cubeMeshId), cue::k_cubeMeshId.size(), modelId);
    auto imported = cue::Scene::parse(modelScene);
    CHECK(imported.has_value());
    CHECK(!imported.try_value()->descriptor().objects[0].mesh->modelMeshIndex);
    CHECK(!cue::Scene::parse(modelScene + "mesh.modelMeshIndex=0\n").has_value());
    auto selectedDescriptor = imported.try_value()->descriptor();
    selectedDescriptor.objects[0].mesh->modelMeshIndex = 0;
    auto selected = cue::Scene::create(std::move(selectedDescriptor));
    CHECK(selected.has_value() && selected.try_value()->descriptor().formatVersion == 11);
    auto persisted = selected.try_value()->serialize();
    CHECK(persisted.has_value());
    auto reloaded = cue::Scene::parse(*persisted.try_value());
    CHECK(reloaded.has_value() && reloaded.try_value()->descriptor().objects[0].mesh &&
          reloaded.try_value()->descriptor().objects[0].mesh->assetId == modelId &&
          reloaded.try_value()->descriptor().objects[0].mesh->modelMeshIndex == 0);
    CHECK(!cue::Scene::parse(*persisted.try_value() + "mesh.modelMeshIndex=2\n").has_value());
    auto invalid = reloaded.try_value()->descriptor();
    invalid.objects[0].mesh->assetId = cue::k_cubeMeshId;
    CHECK(!cue::Scene::create(std::move(invalid)).has_value());

    // 同じ Object を Prefab として保存しても Model 内の Mesh Index を保つ
    auto prefab = cue::Prefab::create(reloaded.try_value()->descriptor());
    CHECK(prefab.has_value());
    auto prefabText = prefab.try_value()->serialize();
    CHECK(prefabText.has_value() && prefabText.try_value()->starts_with("prefabVersion=7\n"));
    auto restoredPrefab = cue::Prefab::parse(*prefabText.try_value());
    CHECK(restoredPrefab.has_value() &&
          restoredPrefab.try_value()->objects().descriptor().objects[0].mesh->modelMeshIndex == 0);
    auto importedWorld = cue::World::create();
    CHECK(importedWorld.has_value());
    world = importedWorld.take_value();
    auto modelInstance = cue::instantiate_scene(*reloaded.try_value(), *world);
    CHECK(modelInstance.has_value() && world->initialize().has_value());
    auto model = world->find_by_id(*modelInstance.try_value(), cue::tests::k_cubeId);
    CHECK(model.has_value());
    auto modelMesh = world->get_component<cue::MeshRendererComponent>(*model.try_value());
    CHECK(modelMesh.has_value() && (*modelMesh.try_value())->mesh_id() == modelId &&
          (*modelMesh.try_value())->model_mesh_index() == 0);
    auto snapshot = cue::extract_render_scene(*world);
    CHECK(snapshot.has_value() && snapshot.try_value()->objects.size() == 1 &&
          snapshot.try_value()->objects[0].modelMeshIndex == 0);
    CHECK(world->shutdown().has_value());

    auto animatedDescriptor = reloaded.try_value()->descriptor();
    cue::AnimationPlayback playback{1, 0.5f, 2.0f, true, false, 0, 0.25f};
    playback.layers = std::make_shared<const cue::AnimationLayers>(cue::AnimationLayers{
        {2, 0.25f, 1.0f, 0.75f, false, false, {0.0f, 0.5f, 1.0f}},
        {3, 0.0f, 2.0f, 0.25f, true, true, {}}});
    cue::AnimationRig rig;
    rig.rootMotion = 0;
    rig.ankles = std::array<std::uint16_t, 2>{3, 6};
    rig.stepHeight = 0.25f;
    playback.rig = std::make_shared<const cue::AnimationRig>(rig);
    animatedDescriptor.objects[0].mesh->animation = playback;
    animatedDescriptor.objects[0].mesh->animationMarkers = {{1, 0.5f, 4}, {0, 0.25f, 2}, {0, 0.0f, 1}, {0, 0.75f, 3}};
    const cue::RenderLine line{{0.0f, -1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.2f, 0.4f, 0.6f, 1.0f}};
    animatedDescriptor.objects[0].line = line;
    animatedDescriptor.objects[0].transform = cue::math::floatTransform{{2.0f, 0.0f, 0.0f}};
    animatedDescriptor.objects[0].transform->scale.y = 2.0f;
    auto animated = cue::Scene::create(animatedDescriptor);
    CHECK(animated.has_value() && animated.try_value()->descriptor().formatVersion == 22);
    auto animatedText = animated.try_value()->serialize();
    CHECK(animatedText.has_value());
    auto animatedReload = cue::Scene::parse(*animatedText.try_value());
    CHECK(animatedReload.has_value() && animatedReload.try_value()->descriptor().objects[0].mesh->animation == playback);
    CHECK(animatedReload.try_value()->descriptor().objects[0].line == line);
    CHECK(animatedReload.try_value()->descriptor().objects[0].mesh->animationMarkers ==
          animatedDescriptor.objects[0].mesh->animationMarkers);
    auto animatedPrefab = cue::Prefab::create(animatedDescriptor);
    CHECK(animatedPrefab.has_value());
    auto animatedPrefabText = animatedPrefab.try_value()->serialize();
    CHECK(animatedPrefabText.has_value() && animatedPrefabText.try_value()->starts_with("prefabVersion=15\n"));
    auto animatedPrefabReload = cue::Prefab::parse(*animatedPrefabText.try_value());
    CHECK(animatedPrefabReload.has_value() &&
          animatedPrefabReload.try_value()->objects().descriptor().objects[0].mesh->animation == playback);
    CHECK(animatedPrefabReload.try_value()->objects().descriptor().objects[0].line == line);

    auto animatedWorld = cue::World::create();
    CHECK(animatedWorld.has_value());
    world = animatedWorld.take_value();
    auto animatedInstance = cue::instantiate_scene(*animatedReload.try_value(), *world);
    CHECK(animatedInstance.has_value() && world->initialize().has_value());
    auto animatedSnapshot = cue::extract_render_scene(*world);
    CHECK(animatedSnapshot.has_value() && animatedSnapshot.try_value()->lines.size() == 1 &&
          animatedSnapshot.try_value()->objects.size() == 1);
    CHECK(animatedSnapshot.try_value()->lines[0] ==
          (cue::RenderLine{{2.0f, -2.0f, 0.0f}, {2.0f, 2.0f, 0.0f}, line.color}));
    CHECK(animatedSnapshot.try_value()->objects[0].animation &&
          animatedSnapshot.try_value()->objects[0].animation->playback == playback);
    auto animatedEntity = world->find_by_id(*animatedInstance.try_value(), cue::tests::k_cubeId);
    CHECK(animatedEntity.has_value());
    auto animatedMesh = world->get_component<cue::MeshRendererComponent>(*animatedEntity.try_value());
    CHECK(animatedMesh.has_value());
    auto &player = **animatedMesh.try_value();
    // 経過時間が 1 周を超えても、遷移先の通知だけを同一 Tick に時刻順で受け取る
    auto events = player;
    CHECK(events.play_animation(0, 0.0f, 2.0f, true, 1.0f).has_value());
    std::vector<std::uint16_t> sent;
    bool valid = true;
    const auto emit = [&](const cue::AnimationPlayback &a_playback, double a_before, double a_after, bool a_initial)
    {
        valid = valid && events.emit_animation_markers(a_playback, a_before, a_after, a_initial, 1.0,
            [&](const cue::AnimationMarker &a_marker)
            {
                sent.push_back(a_marker.eventId);
                return true;
            });
    };
    events.advance_animation(0.625, 1.0f, emit);
    const std::vector<std::uint16_t> expected{1, 2, 3, 1, 2};
    CHECK(valid && sent == expected);
    sent.clear();
    CHECK(events.seek_animation(0.25f).has_value());
    events.advance_animation(0.125, 1.0f, emit);
    CHECK(valid && sent.empty());
    CHECK(events.set_animation_playing(false).has_value());
    events.advance_animation(0.5, 1.0f, emit);
    CHECK(sent.empty());
    player.advance_animation(0.25);
    CHECK(player.play_animation(2, 0.0f, 1.0f, true, 0.5f).has_value());
    CHECK(player.animation()->playback.fromClip == 1 && player.animation()->fromStartSeconds == 1.0);
    CHECK(player.animation()->layerOffsetSeconds == 0.25 && player.animation()->playback.layers &&
          *player.animation()->playback.layers == *playback.layers);
    player.advance_animation(0.125);
    auto interrupted = player;
    CHECK(interrupted.play_animation(0, 0.0f, 1.0f, true, 0.25f).has_value());
    const auto captured = interrupted.animation()->interruptedPose;
    CHECK(captured && captured->size() == 2 && (*captured)[0].clip == 1 && (*captured)[0].seconds == 1.25 &&
          (*captured)[1].clip == 2 && (*captured)[1].seconds == 0.125 && (*captured)[1].weight == 0.25f);
    CHECK(interrupted.play_animation(0, 0.0f, 1.0f, true, 0.25f).has_value());
    CHECK(interrupted.animation()->interruptedPose->size() == 2);
    interrupted.advance_animation(0.25);
    CHECK(!interrupted.animation()->interruptedPose);
    CHECK(player.set_animation_playing(false).has_value());
    player.advance_animation(0.25);
    CHECK(player.animation()->elapsedSeconds == 0.125);
    CHECK(player.seek_animation(0.25f).has_value() && !player.animation()->playback.fromClip &&
          player.animation()->playback.startSeconds == 0.25f);
    CHECK(world->shutdown().has_value());
    return true;
}

/// @brief Scene と Prefab の遷移設定から同じ状態を作り、再生中の Pose を Snapshot へ渡す
bool verify_locomotion_schema()
{
    auto original = cue::Scene::parse(cue::tests::k_sceneText);
    CHECK(original.has_value());
    auto descriptor = original.try_value()->descriptor();
    auto &object = descriptor.objects[0];
    constexpr cue::AnimationLocomotion k_locomotion{{0, 1, 2}, 0.5f, 3.0f, 0.25f};
    object.mesh = cue::SceneMeshDescriptor{"d2df3714-e31d-4b90-b779-b39c23f550cb"};
    object.mesh->locomotion = k_locomotion;
    object.collider.emplace().layer = 31;

    auto prefabDescriptor = descriptor;
    prefabDescriptor.objects[0].scripts.push_back({"a57073d8-0790-4c3a-beb1-57374ca84bb5", "test.Movement", 1, true, {}});
    const auto prefab = cue::Prefab::create(std::move(prefabDescriptor));
    CHECK(prefab.has_value());
    const auto prefabText = prefab.try_value()->serialize();
    CHECK(prefabText.has_value() && prefabText.try_value()->starts_with("prefabVersion=15\n"));
    const auto prefabParsed = cue::Prefab::parse(*prefabText.try_value());
    CHECK(prefabParsed.has_value());
    const auto &prefabObject = prefabParsed.try_value()->objects().descriptor().objects.front();
    CHECK(prefabObject.mesh->locomotion == k_locomotion && prefabObject.collider->layer == 31);
    CHECK(prefabObject.scripts.size() == 1 && prefabObject.scripts.front().typeId == "test.Movement");

    const auto scene = cue::Scene::create(descriptor);
    CHECK(scene.has_value());
    const auto sceneText = scene.try_value()->serialize();
    CHECK(sceneText.has_value() && sceneText.try_value()->starts_with("formatVersion=22\n"));
    const auto sceneParsed = cue::Scene::parse(*sceneText.try_value());
    CHECK(sceneParsed.has_value());
    const auto &sceneObject = sceneParsed.try_value()->descriptor().objects.front();
    CHECK(sceneObject.mesh->locomotion == k_locomotion && sceneObject.collider->layer == 31);
    object.mesh->locomotion->runSpeed = 0.25f;
    CHECK(!cue::Scene::create(descriptor).has_value());

    auto created = cue::World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    const auto instance = cue::instantiate_scene(*sceneParsed.try_value(), *world);
    CHECK(instance.has_value() && world->initialize().has_value());
    const auto entity = world->find_by_id(*instance.try_value(), sceneObject.objectId);
    CHECK(entity.has_value());
    const auto mesh = world->get_component<cue::MeshRendererComponent>(*entity.try_value());
    const auto collider = world->get_component<cue::ColliderComponent>(*entity.try_value());
    CHECK(mesh.has_value() && collider.has_value() && (*collider.try_value())->layer == 31);
    auto &player = **mesh.try_value();
    CHECK(player.animation() && player.animation()->playback.clip == 0);
    CHECK(!player.set_animation_speed(-1.0f).has_value() && player.set_animation_speed(0.5f).has_value());
    player.advance_animation(0.125);
    CHECK(player.animation()->playback.clip == 1 && player.animation()->playback.fromClip == 0);
    CHECK(player.set_animation_speed(3.0f).has_value());
    player.advance_animation(0.125);
    CHECK(player.animation()->playback.clip == 1);
    player.advance_animation(0.125);
    const auto snapshot = cue::extract_render_scene(*world);
    CHECK(snapshot.has_value() && snapshot.try_value()->objects.size() == 1);
    const auto &pose = snapshot.try_value()->objects[0].animation;
    CHECK(pose && pose->playback.clip == 2 && pose->playback.fromClip == 1 && pose->fromStartSeconds == 0.25);

    // 旧設定の状態遷移と独立して、位相同期と攻撃の優先度を Scene 保存後も保持する
    auto synced = k_locomotion;
    synced.synchronizeStride = true;
    auto motionScene = scene.try_value()->descriptor();
    auto &motionMesh = *motionScene.objects[0].mesh;
    motionMesh.locomotion = synced;
    motionMesh.animation.emplace().layers = std::make_shared<const cue::AnimationLayers>(cue::AnimationLayers{
        {3, 0.0f, 1.0f, 1.0f, false, false, {0.0f, 1.0f}, 0.1f, true, true, 4},
        {4, 0.0f, 1.0f, 1.0f, false, false, {0.0f, 1.0f}, 0.1f, true, true, 2}});
    auto enabled = cue::Scene::create(motionScene);
    CHECK(enabled.has_value());
    auto synchronizedText = enabled.try_value()->serialize();
    CHECK(synchronizedText.has_value());
    auto restored = cue::Scene::parse(*synchronizedText.try_value());
    CHECK(restored.has_value());
    const auto &configured = *restored.try_value()->descriptor().objects[0].mesh;
    CHECK(configured.animation == motionMesh.animation && configured.locomotion == synced);
    CHECK(player.configure_locomotion(synced, configured.animation->layers).has_value());
    CHECK(player.set_animation_speed(1.75f).has_value());
    player.advance_animation(0.25);
    CHECK(player.animation()->motion.runWeight == 0.5f);
    CHECK(player.play_animation(3, 0.0f, 1.0f, false, 0.0f).has_value());
    CHECK(player.play_animation(4, 0.0f, 1.0f, false, 0.0f).has_value());
    CHECK(player.action_clip() == 3 && player.animation()->playback.clip == 1);
    const std::array attackMarkers{cue::AnimationMarker{3, 0.5f, 99}};
    CHECK(player.set_animation_markers(attackMarkers).has_value());
    unsigned exits = 0;
    const auto onInterval = [&](const cue::AnimationPlayback &a_clip, double a_before, double a_after, bool a_start)
    {
        if (a_clip.clip == 3 && !player.emit_animation_markers(a_clip, a_before, a_after, a_start, 0.5,
            [&](const cue::AnimationMarker &a_marker)
            {
                exits += a_marker.eventId == 99;
                return true;
            }))
        {
            exits = 100;
        }
    };
    CHECK(player.set_animation_speed(3.0f).has_value());
    player.advance_animation(0.25, {}, onInterval, 0.5f);
    CHECK(player.animation()->motion.runWeight == 1.0f && player.animation()->motion.actionSeconds == 0.25);
    player.advance_animation(0.25, {}, onInterval, 0.5f);
    CHECK(!player.action_clip() && exits == 1 && player.animation()->elapsedSeconds == 0.75);

    // 追加ノード・往復しきい値・重み・個別遷移時間を Scene と Prefab の両方で保持する
    auto graph = synced;
    graph.blendWeights = {1.0f, 3.0f};
    graph.exitRatios = {0.5f, 0.75f};
    graph.transitions = {0.0f, 0.125f, 0.25f};
    graph.extraStates[0] = {4, 5.0f, 0.8f, 0.5f};
    graph.extraCount = 1;
    auto extended = scene.try_value()->descriptor();
    extended.objects[0].mesh->locomotion = graph;
    auto extendedScene = cue::Scene::create(extended);
    auto extendedPrefab = cue::Prefab::create(extended);
    CHECK(extendedScene.has_value() && extendedPrefab.has_value());
    auto sceneData = extendedScene.try_value()->serialize();
    auto prefabData = extendedPrefab.try_value()->serialize();
    CHECK(sceneData.has_value() && sceneData.try_value()->starts_with("formatVersion=24\n"));
    CHECK(prefabData.has_value() && prefabData.try_value()->starts_with("prefabVersion=17\n"));
    const auto loadScene = cue::Scene::parse(*sceneData.try_value());
    const auto loadPrefab = cue::Prefab::parse(*prefabData.try_value());
    CHECK(loadScene.has_value() && loadScene.try_value()->descriptor().objects[0].mesh->locomotion == graph);
    CHECK(loadPrefab.has_value() && loadPrefab.try_value()->objects().descriptor().objects[0].mesh->locomotion == graph);
    CHECK(player.configure_locomotion(*loadScene.try_value()->descriptor().objects[0].mesh->locomotion).has_value());
    CHECK(player.set_animation_speed(1.75f).has_value());
    player.advance_animation(0.125);
    CHECK(player.locomotion_state() == 1 && player.animation()->motion.runWeight == 0.75f);
    CHECK(player.animation()->playback.transitionSeconds == 0.125f);
    CHECK(player.set_animation_speed(5.0f).has_value());
    player.advance_animation(0.5);
    CHECK(player.locomotion_state() == 3 && player.animation()->playback.clip == 4);
    CHECK(player.set_animation_speed(4.1f).has_value());
    player.advance_animation(0.5);
    CHECK(player.locomotion_state() == 3);
    CHECK(player.set_animation_speed(3.9f).has_value());
    player.advance_animation(0.25);
    CHECK(player.locomotion_state() == 2 && player.animation()->motion.runWeight == 1.0f);
    CHECK(player.set_animation_speed(0.0f).has_value());
    player.advance_animation(0.01);
    CHECK(player.locomotion_state() == 0 && player.animation()->playback.clip == 0);
    graph.extraStates[0].enterSpeed = 1;
    CHECK(!player.configure_locomotion(graph).has_value());
    graph.extraCount = graph.extraStates.size() + 1;
    CHECK(!cue::is_valid_animation_locomotion(graph));
    CHECK(world->shutdown().has_value());
    return true;
}

/// @brief SkyBox は v18 で保存し、製品索引は同じ Texture ID を一つだけ持つ
bool verify_skybox_schema()
{
    auto legacy = cue::Scene::parse(cue::tests::k_sceneText);
    CHECK(legacy.has_value() && !legacy.try_value()->descriptor().skybox);
    auto descriptor = legacy.try_value()->descriptor();
    const cue::SceneSkyboxDescriptor skybox{"d2df3714-e31d-4b90-b779-b39c23f550cb", 1.25f, 2.0f};
    descriptor.skybox = skybox;
    auto scene = cue::Scene::create(descriptor);
    CHECK(scene.has_value() && scene.try_value()->descriptor().formatVersion == 18);
    const auto text = scene.try_value()->serialize();
    CHECK(text.has_value() && text.try_value()->starts_with("formatVersion=18\n"));
    auto restored = cue::Scene::parse(*text.try_value());
    CHECK(restored.has_value() && restored.try_value()->descriptor().skybox == skybox);
    CHECK(!cue::Prefab::create(descriptor).has_value());

    const auto sceneId = cue::AssetId::parse(descriptor.sceneId, cue::AssetKind::Scene);
    auto skyboxId = cue::AssetId::parse(skybox.textureAssetId, cue::AssetKind::Texture);
    auto wrongKindId = cue::AssetId::parse(skybox.textureAssetId, cue::AssetKind::Material);
    CHECK(sceneId.has_value() && skyboxId.has_value() && wrongKindId.has_value());
    const auto bytes = std::as_bytes(std::span{*text.try_value()});
    const std::array dependencies{skyboxId.take_value()};
    const std::array wrongDependencies{wrongKindId.take_value()};
    const std::array duplicateDependencies{dependencies.front(), dependencies.front()};
    CHECK(cue::Scene::parse_packed(bytes, *sceneId.try_value(), dependencies).has_value());
    CHECK(!cue::Scene::parse_packed(bytes, *sceneId.try_value(), {}).has_value());
    CHECK(!cue::Scene::parse_packed(bytes, *sceneId.try_value(), wrongDependencies).has_value());
    CHECK(!cue::Scene::parse_packed(bytes, *sceneId.try_value(), duplicateDependencies).has_value());

    for (const auto &[from, to] :
         {std::pair{"formatVersion=18", "formatVersion=17"},
          std::pair{"skybox.rotationRadians=1.25", "skybox.rotationRadians=nan"},
          std::pair{"skybox.intensity=2", "skybox.intensity=-1"},
          std::pair{"skybox.intensity=2", ""},
          std::pair{"skybox.intensity=2", "skybox.intensity=2\nskybox.intensity=1"}})
    {
        auto invalid = *text.try_value();
        const auto position = invalid.find(from);
        CHECK(position != std::string::npos);
        invalid.replace(position, std::char_traits<char>::length(from), to);
        CHECK(!cue::Scene::parse(invalid).has_value());
    }
    descriptor.skybox->isDiffuseIblEnabled = true;
    descriptor.skybox->diffuseIblIntensity = 0.75f;
    auto authored = cue::Scene::create(descriptor);
    CHECK(authored.has_value() && authored.try_value()->descriptor().formatVersion == 19);
    const auto authoringText = authored.try_value()->serialize();
    CHECK(authoringText.has_value() &&
          authoringText.try_value()->find("skybox.diffuseIblCoefficients=") == std::string::npos);
    const auto reopened = cue::Scene::parse(*authoringText.try_value());
    CHECK(reopened.has_value() && reopened.try_value()->descriptor().skybox == descriptor.skybox);

    // 制作本文が上限ちょうどの状態で、Cook が追加する拡散・鏡面 IBL の行だけを別枠で許可する
    auto full = *authoringText.try_value() + '#';
    full.resize(cue::Scene::k_maxFileBytes, 'x');
    CHECK(cue::Scene::parse(full).has_value());
    full.replace(0, std::string_view("formatVersion=19").size(), "formatVersion=20");
    const std::string header = "skybox.specularIblCooked=true\n"
                               "skybox.diffuseIblCoefficients=1,0,0,0,1,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0\n";
    const auto loadPacked = [&](const std::string &a_text)
    {
        return cue::Scene::parse_packed(std::as_bytes(std::span{a_text}), *sceneId.try_value(), dependencies);
    };
    const auto fullPacked = loadPacked(header + full);
    CHECK(fullPacked.has_value() && fullPacked.try_value()->descriptor().skybox->hasCookedSpecularIbl &&
          fullPacked.try_value()->descriptor().skybox->cookedDiffuseIbl.has_value());
    CHECK(!cue::Scene::parse(header + full).has_value());
    CHECK(!loadPacked(full + 'x').has_value() && !loadPacked(header + full + 'x').has_value());
    CHECK(!loadPacked("skybox.specularIblCooked=true" + std::string(cue::k_maxSceneCookHeaderBytes, ' ') + "\n" +
                      *authoringText.try_value()).has_value());

    descriptor.skybox->cookedDiffuseIbl.emplace();
    descriptor.skybox->cookedDiffuseIbl->at(3) = {-0.5f, 2.0f, 0.0f};
    const auto cooked = cue::Scene::create(descriptor);
    CHECK(cooked.has_value());
    const auto cookedText = cooked.try_value()->serialize();
    CHECK(cookedText.has_value());
    const auto packed = cue::Scene::parse_packed(std::as_bytes(std::span{*cookedText.try_value()}),
                                              *sceneId.try_value(), dependencies);
    CHECK(packed.has_value() && packed.try_value()->descriptor().skybox == descriptor.skybox);
    descriptor.skybox->isSpecularIblEnabled = true;
    descriptor.skybox->specularIblIntensity = 0.25f;
    descriptor.skybox->hasCookedSpecularIbl = true;
    const auto specular = cue::Scene::create(descriptor);
    CHECK(specular.has_value() && specular.try_value()->descriptor().formatVersion == 20);
    const auto specularText = specular.try_value()->serialize();
    CHECK(specularText.has_value());
    const auto reopenedSpecular = cue::Scene::parse(*specularText.try_value());
    CHECK(reopenedSpecular.has_value() && reopenedSpecular.try_value()->descriptor().skybox == descriptor.skybox);
    return true;
}

/// @brief 旧 Scene に照明を追加したときの版更新と、編集・製品向けの保存契約を検証する
bool verify_lighting_schema()
{
    auto legacy = cue::Scene::parse(cue::tests::k_sceneText);
    CHECK(legacy.has_value() && legacy.try_value()->descriptor().formatVersion == 1);
    auto descriptor = legacy.try_value()->descriptor();
    CHECK(!descriptor.ambientLight && !descriptor.objects.front().pointLight);
    const cue::SceneAmbientLightDescriptor ambient{{0.25f, 0.5f, 1.0f}, 0.5f};
    const cue::ScenePointLightDescriptor point{{1.0f, 0.5f, 0.25f}, 2.0f, 3.5f};
    descriptor.ambientLight = ambient;
    descriptor.objects.front().pointLight = point;
    auto scene = cue::Scene::create(descriptor);
    CHECK(scene.has_value() && scene.try_value()->descriptor().formatVersion == 8);
    auto text = scene.try_value()->serialize();
    CHECK(text.has_value());
    auto restored = cue::Scene::parse(*text.try_value());
    CHECK(restored.has_value() && restored.try_value()->descriptor().ambientLight == ambient &&
          restored.try_value()->descriptor().objects.front().pointLight == point);

    for (const auto &[from, to] :
         {std::pair{"formatVersion=8", "formatVersion=7"}, std::pair{"ambientLight.intensity=0.5", ""},
          std::pair{"ambientLight.color=0.25,0.5,1", "ambientLight.color=0.25,0.5,2"},
          std::pair{"pointLight.color=1,0.5,0.25", "pointLight.color=nan,0.5,0.25"},
          std::pair{"pointLight.intensity=2", "pointLight.intensity=-1"},
          std::pair{"pointLight.range=3.5", "pointLight.range=0"},
          std::pair{"pointLight.range=3.5", ""},
          std::pair{"pointLight.range=3.5", "pointLight.range=3.5\npointLight.range=2"}})
    {
        std::string invalid(*text.try_value());
        const auto position = invalid.find(from);
        CHECK(position != std::string::npos);
        invalid.replace(position, std::char_traits<char>::length(from), to);
        CHECK(!cue::Scene::parse(invalid).has_value());
    }

    CHECK(!cue::Prefab::create(descriptor).has_value());
    descriptor.ambientLight.reset();
    auto prefab = cue::Prefab::create(descriptor);
    CHECK(prefab.has_value());
    auto prefabText = prefab.try_value()->serialize();
    CHECK(prefabText.has_value() && prefabText.try_value()->starts_with("prefabVersion=4\n"));
    auto restoredPrefab = cue::Prefab::parse(*prefabText.try_value());
    CHECK(restoredPrefab.has_value() &&
          restoredPrefab.try_value()->objects().descriptor().objects.front().pointLight == point);
    auto oldPrefab = prefabText.take_value();
    oldPrefab[std::string_view("prefabVersion=").size()] = '3';
    CHECK(!cue::Prefab::parse(oldPrefab).has_value());

    // 点光源の影を有効にした場合だけ版を進め、旧版に混入した項目や Boolean 以外の値を拒否する
    auto shadowPoint = point;
    shadowPoint.castsShadow = true;
    descriptor.objects.front().pointLight = shadowPoint;
    auto shadowScene = cue::Scene::create(descriptor);
    CHECK(shadowScene.has_value());
    auto shadowText = shadowScene.try_value()->serialize();
    CHECK(shadowText.has_value() && shadowText.try_value()->starts_with("formatVersion=16\n"));
    auto restoredShadow = cue::Scene::parse(*shadowText.try_value());
    CHECK(restoredShadow.has_value() && restoredShadow.try_value()->descriptor().objects.front().pointLight == shadowPoint);
    constexpr std::string_view k_shadowSetting = "pointLight.castsShadow=true";
    auto invalidShadow = *shadowText.try_value();
    const auto shadowPosition = invalidShadow.find(k_shadowSetting);
    CHECK(shadowPosition != std::string::npos);
    invalidShadow.replace(shadowPosition, k_shadowSetting.size(), "pointLight.castsShadow=1");
    CHECK(!cue::Scene::parse(invalidShadow).has_value());
    shadowText.try_value()->replace(0, std::string_view("formatVersion=16").size(), "formatVersion=15");
    CHECK(!cue::Scene::parse(*shadowText.try_value()).has_value());
    shadowText.try_value()->erase(shadowPosition, k_shadowSetting.size() + 1);
    auto priorScene = cue::Scene::parse(*shadowText.try_value());
    CHECK(priorScene.has_value() && priorScene.try_value()->descriptor().objects.front().pointLight == point);

    auto shadowPrefab = cue::Prefab::create(std::move(descriptor));
    CHECK(shadowPrefab.has_value());
    auto shadowPrefabText = shadowPrefab.try_value()->serialize();
    CHECK(shadowPrefabText.has_value() && shadowPrefabText.try_value()->starts_with("prefabVersion=12\n"));
    auto restoredShadowPrefab = cue::Prefab::parse(*shadowPrefabText.try_value());
    CHECK(restoredShadowPrefab.has_value() &&
          restoredShadowPrefab.try_value()->objects().descriptor().objects.front().pointLight == shadowPoint);
    shadowPrefabText.try_value()->replace(0, std::string_view("prefabVersion=12").size(), "prefabVersion=11");
    CHECK(!cue::Prefab::parse(*shadowPrefabText.try_value()).has_value());
    const auto prefabShadowPosition = shadowPrefabText.try_value()->find(k_shadowSetting);
    CHECK(prefabShadowPosition != std::string::npos);
    shadowPrefabText.try_value()->erase(prefabShadowPosition, k_shadowSetting.size() + 1);
    auto priorPrefab = cue::Prefab::parse(*shadowPrefabText.try_value());
    CHECK(priorPrefab.has_value() && priorPrefab.try_value()->objects().descriptor().objects.front().pointLight == point);

    auto worldResult = cue::World::create();
    CHECK(worldResult.has_value());
    auto world = worldResult.take_value();
    auto instance = cue::instantiate_scene(*restoredShadow.try_value(), *world);
    CHECK(instance.has_value() && world->initialize().has_value());
    auto snapshot = cue::extract_render_scene(*world);
    CHECK(snapshot.has_value() && snapshot.try_value()->pointLights.size() == 1 &&
          snapshot.try_value()->pointLights.front().castsShadow == 1u);
    CHECK(world->shutdown().has_value());
    return true;
}

/// @brief 同一 Object の点光源と平行光源を独立して保存し、旧版で読めない項目は拒否する
bool verify_directional_light_schema()
{
    auto legacy = cue::Scene::parse(cue::tests::k_sceneText);
    CHECK(legacy.has_value());
    auto descriptor = legacy.try_value()->descriptor();
    const cue::SceneAmbientLightDescriptor ambient{{0.125f, 0.25f, 0.5f}, 0.25f};
    const cue::ScenePointLightDescriptor point{{0.75f, 0.25f, 0.125f}, 1.25f, 4.0f};
    const cue::SceneDirectionalLightDescriptor first{{0.25f, 0.5f, 1.0f}, 0.75f};
    const cue::SceneDirectionalLightDescriptor second{{1.0f, 0.25f, 0.125f}, 0.5f};
    descriptor.ambientLight = ambient;
    descriptor.objects[0].pointLight = point;
    descriptor.objects[0].directionalLight = first;
    cue::SceneObjectDescriptor fill;
    fill.objectId = "46ca2ead-3eac-4676-902f-0f7abad92826";
    fill.name = "Fill Light";
    fill.directionalLight = second;
    descriptor.objects.push_back(std::move(fill));

    auto scene = cue::Scene::create(descriptor);
    CHECK(scene.has_value() && scene.try_value()->descriptor().formatVersion == 12);
    auto packed = scene.try_value()->serialize();
    CHECK(packed.has_value() && packed.try_value()->starts_with("formatVersion=12\n"));
    auto id = cue::AssetId::parse(descriptor.sceneId, cue::AssetKind::Scene);
    CHECK(id.has_value());
    const auto bytes = std::as_bytes(std::span(packed.try_value()->data(), packed.try_value()->size()));
    auto restored = cue::Scene::parse_packed(bytes, *id.try_value(), {});
    CHECK(restored.has_value() && restored.try_value()->descriptor().ambientLight == ambient);
    const auto &objects = restored.try_value()->descriptor().objects;
    CHECK(objects[0].pointLight == point && objects[0].directionalLight == first);
    CHECK(!objects[1].pointLight && objects[1].directionalLight == second);

    for (const auto &[from, to] :
         {std::pair{"formatVersion=12", "formatVersion=11"},
          std::pair{"directionalLight.intensity=0.75", ""},
          std::pair{"directionalLight.intensity=0.75", "directionalLight.intensity=-1"},
          std::pair{"directionalLight.color=0.25,0.5,1", "directionalLight.color=0.25,0.5,2"},
          std::pair{"directionalLight.intensity=0.75", "directionalLight.intensity=0.75\ndirectionalLight.intensity=1"}})
    {
        auto invalid = *packed.try_value();
        const auto position = invalid.find(from);
        CHECK(position != std::string::npos);
        invalid.replace(position, std::char_traits<char>::length(from), to);
        CHECK(!cue::Scene::parse(invalid).has_value());
    }

    descriptor.ambientLight.reset();
    auto prefab = cue::Prefab::create(descriptor);
    CHECK(prefab.has_value());
    auto prefabText = prefab.try_value()->serialize();
    CHECK(prefabText.has_value() && prefabText.try_value()->starts_with("prefabVersion=8\n"));
    auto restoredPrefab = cue::Prefab::parse(*prefabText.try_value());
    CHECK(restoredPrefab.has_value());
    const auto &prefabObjects = restoredPrefab.try_value()->objects().descriptor().objects;
    CHECK(prefabObjects[0].pointLight == point && prefabObjects[0].directionalLight == first);
    CHECK(prefabObjects[1].directionalLight == second);
    (*prefabText.try_value())[std::string_view("prefabVersion=").size()] = '7';
    CHECK(!cue::Prefab::parse(*prefabText.try_value()).has_value());

    // 影を有効にした Light だけが新しい版の Scene と Prefab で設定を維持する
    descriptor.objects[0].directionalLight->castsShadow = true;
    auto shadowScene = cue::Scene::create(descriptor);
    CHECK(shadowScene.has_value());
    auto shadowText = shadowScene.try_value()->serialize();
    CHECK(shadowText.has_value() && shadowText.try_value()->starts_with("formatVersion=13\n"));
    const auto shadowBytes = std::as_bytes(std::span(shadowText.try_value()->data(), shadowText.try_value()->size()));
    auto packedShadow = cue::Scene::parse_packed(shadowBytes, *id.try_value(), {});
    CHECK(packedShadow.has_value() && packedShadow.try_value()->descriptor().objects[0].directionalLight->castsShadow &&
          !packedShadow.try_value()->descriptor().objects[1].directionalLight->castsShadow);
    const auto shadowPosition = shadowText.try_value()->find("castsShadow=true");
    CHECK(shadowPosition != std::string::npos);
    auto invalidShadow = *shadowText.try_value();
    invalidShadow.replace(shadowPosition, std::string_view("castsShadow=true").size(), "castsShadow=1");
    CHECK(!cue::Scene::parse(invalidShadow).has_value());
    (*shadowText.try_value())[std::string_view("formatVersion=1").size()] = '2';
    CHECK(!cue::Scene::parse(*shadowText.try_value()).has_value());

    auto shadowPrefab = cue::Prefab::create(std::move(descriptor));
    CHECK(shadowPrefab.has_value());
    auto shadowPrefabText = shadowPrefab.try_value()->serialize();
    CHECK(shadowPrefabText.has_value() && shadowPrefabText.try_value()->starts_with("prefabVersion=9\n"));
    auto roundTripPrefab = cue::Prefab::parse(*shadowPrefabText.try_value());
    CHECK(roundTripPrefab.has_value() &&
          roundTripPrefab.try_value()->objects().descriptor().objects[0].directionalLight->castsShadow);
    (*shadowPrefabText.try_value())[std::string_view("prefabVersion=").size()] = '8';
    CHECK(!cue::Prefab::parse(*shadowPrefabText.try_value()).has_value());
    return true;
}

/// @brief スポットライトの円錐と影設定の保存、旧版の互換性、World への実体化を検証する
bool verify_spot_light_schema()
{
    auto legacy = cue::Scene::parse(cue::tests::k_sceneText);
    CHECK(legacy.has_value() && !legacy.try_value()->descriptor().objects.front().spotLight);
    auto descriptor = legacy.try_value()->descriptor();
    const cue::SceneSpotLightDescriptor spot{{0.5f, 0.75f, 1.0f}, 1.5f, 6.0f, 10.0f, 25.0f};
    descriptor.objects.front().spotLight = spot;
    auto scene = cue::Scene::create(descriptor);
    CHECK(scene.has_value());
    auto text = scene.try_value()->serialize();
    CHECK(text.has_value() && text.try_value()->starts_with("formatVersion=14\n"));
    auto restored = cue::Scene::parse(*text.try_value());
    CHECK(restored.has_value() && restored.try_value()->descriptor().objects.front().spotLight == spot);
    for (const auto &[from, to] : {std::pair{"formatVersion=14", "formatVersion=13"},
        std::pair{"spotLight.range=6", "spotLight.range=-1"},
        std::pair{"spotLight.innerAngleDegrees=10", "spotLight.innerAngleDegrees=25"},
        std::pair{"spotLight.outerAngleDegrees=25", "spotLight.outerAngleDegrees=90"},
        std::pair{"spotLight.outerAngleDegrees=25", ""}})
    {
        auto invalid = *text.try_value();
        const auto position = invalid.find(from);
        CHECK(position != std::string::npos);
        invalid.replace(position, std::char_traits<char>::length(from), to);
        CHECK(!cue::Scene::parse(invalid).has_value());
    }
    CHECK(!cue::is_valid_spot_light_angles(0.0f, 0.0001f));

    auto prefab = cue::Prefab::create(descriptor);
    CHECK(prefab.has_value());
    auto prefabText = prefab.try_value()->serialize();
    CHECK(prefabText.has_value() && prefabText.try_value()->starts_with("prefabVersion=10\n"));
    auto restoredPrefab = cue::Prefab::parse(*prefabText.try_value());
    CHECK(restoredPrefab.has_value() &&
          restoredPrefab.try_value()->objects().descriptor().objects.front().spotLight == spot);
    prefabText.try_value()->replace(0, std::string_view("prefabVersion=10").size(), "prefabVersion=9");
    CHECK(!cue::Prefab::parse(*prefabText.try_value()).has_value());

    // 影を有効にしたときだけ版を進め、旧版に混入した影設定や Boolean 以外の値を拒否する
    auto shadowSpot = spot;
    shadowSpot.castsShadow = true;
    descriptor.objects.front().spotLight = shadowSpot;
    auto shadowScene = cue::Scene::create(descriptor);
    CHECK(shadowScene.has_value());
    auto shadowText = shadowScene.try_value()->serialize();
    CHECK(shadowText.has_value() && shadowText.try_value()->starts_with("formatVersion=15\n"));
    auto restoredShadow = cue::Scene::parse(*shadowText.try_value());
    CHECK(restoredShadow.has_value() && restoredShadow.try_value()->descriptor().objects.front().spotLight == shadowSpot);
    constexpr std::string_view k_shadowSetting = "spotLight.castsShadow=true";
    auto invalidShadow = *shadowText.try_value();
    const auto shadowPosition = invalidShadow.find(k_shadowSetting);
    CHECK(shadowPosition != std::string::npos);
    invalidShadow.replace(shadowPosition, k_shadowSetting.size(), "spotLight.castsShadow=1");
    CHECK(!cue::Scene::parse(invalidShadow).has_value());
    shadowText.try_value()->replace(0, std::string_view("formatVersion=15").size(), "formatVersion=14");
    CHECK(!cue::Scene::parse(*shadowText.try_value()).has_value());

    auto shadowPrefab = cue::Prefab::create(std::move(descriptor));
    CHECK(shadowPrefab.has_value());
    auto shadowPrefabText = shadowPrefab.try_value()->serialize();
    CHECK(shadowPrefabText.has_value() && shadowPrefabText.try_value()->starts_with("prefabVersion=11\n"));
    auto restoredShadowPrefab = cue::Prefab::parse(*shadowPrefabText.try_value());
    CHECK(restoredShadowPrefab.has_value() &&
          restoredShadowPrefab.try_value()->objects().descriptor().objects.front().spotLight == shadowSpot);
    shadowPrefabText.try_value()->replace(0, std::string_view("prefabVersion=11").size(), "prefabVersion=10");
    CHECK(!cue::Prefab::parse(*shadowPrefabText.try_value()).has_value());

    auto worldResult = cue::World::create();
    CHECK(worldResult.has_value());
    auto world = worldResult.take_value();
    auto instance = cue::instantiate_scene(*restoredShadow.try_value(), *world);
    CHECK(instance.has_value() && world->initialize().has_value());
    auto snapshot = cue::extract_render_scene(*world);
    CHECK(snapshot.has_value() && snapshot.try_value()->spotLights.size() == 1);
    const auto &light = snapshot.try_value()->spotLights.front();
    const auto angles = cue::spot_light_angle_cosines(spot.innerAngleDegrees, spot.outerAngleDegrees);
    CHECK(angles && light.color == spot.color && light.intensity == spot.intensity && light.range == spot.range &&
          light.cosInnerAngle == angles->inner && light.cosOuterAngle == angles->outer &&
          light.direction == (cue::math::float3{0.0f, 0.0f, -1.0f}) && light.castsShadow == 1u);
    CHECK(world->shutdown().has_value());
    return true;
}

/// @brief Scene と Prefab が音源の有無・保存設定を区別し、Pack 上も正しい型の依存先を要求する
bool verify_audio_source_schema()
{
    auto legacy = cue::Scene::parse(cue::tests::k_sceneText);
    CHECK(legacy.has_value());
    auto descriptor = legacy.try_value()->descriptor();
    CHECK(!descriptor.objects.front().audioSource);

    const cue::SceneAudioSourceDescriptor audio{"46ca2ead-3eac-4676-902f-0f7abad92826", 0.5f, false, true};
    descriptor.objects.front().audioSource = audio;
    auto scene = cue::Scene::create(descriptor);
    CHECK(scene.has_value() && scene.try_value()->descriptor().formatVersion == 9);
    auto text = scene.try_value()->serialize();
    CHECK(text.has_value() && text.try_value()->starts_with("formatVersion=9\n"));
    auto restored = cue::Scene::parse(*text.try_value());
    CHECK(restored.has_value() && restored.try_value()->descriptor().objects.front().audioSource == audio);

    auto id = cue::AssetId::parse(descriptor.sceneId, cue::AssetKind::Scene);
    auto audioId = cue::AssetId::parse(audio.clipAssetId, cue::AssetKind::Audio);
    auto wrongKind = cue::AssetId::parse(audio.clipAssetId, cue::AssetKind::Material);
    CHECK(id.has_value() && audioId.has_value() && wrongKind.has_value());
    const auto bytes = std::as_bytes(std::span(text.try_value()->data(), text.try_value()->size()));
    CHECK(cue::Scene::parse_packed(bytes, *id.try_value(), std::span(audioId.try_value(), 1)).has_value());
    CHECK(!cue::Scene::parse_packed(bytes, *id.try_value(), std::span(wrongKind.try_value(), 1)).has_value());
    CHECK(!cue::Scene::parse_packed(bytes, *id.try_value(), {}).has_value());

    for (const auto &[from, to] :
         {std::pair{"formatVersion=9", "formatVersion=8"}, std::pair{"audio.volume=0.5", "audio.volume=2"},
          std::pair{"audio.volume=0.5", "audio.volume=nan"}, std::pair{"audio.playOnStart=false", ""},
          std::pair{"audio.loop=true", "audio.loop=1"}, std::pair{"audio.loop=true", "audio.loop=true\naudio.loop=false"}})
    {
        auto invalid = *text.try_value();
        const auto position = invalid.find(from);
        CHECK(position != std::string::npos);
        invalid.replace(position, std::char_traits<char>::length(from), to);
        CHECK(!cue::Scene::parse(invalid).has_value());
    }

    auto prefab = cue::Prefab::create(descriptor);
    CHECK(prefab.has_value());
    auto prefabText = prefab.try_value()->serialize();
    CHECK(prefabText.has_value() && prefabText.try_value()->starts_with("prefabVersion=5\n"));
    auto restoredPrefab = cue::Prefab::parse(*prefabText.try_value());
    CHECK(restoredPrefab.has_value() &&
          restoredPrefab.try_value()->objects().descriptor().objects.front().audioSource == audio);
    (*prefabText.try_value())[std::string_view("prefabVersion=").size()] = '4';
    CHECK(!cue::Prefab::parse(*prefabText.try_value()).has_value());

    // Trigger の通過検出とレイヤーマスクを Scene / Prefab 両方で保存する
    auto sensor = descriptor;
    auto &collider = sensor.objects.front().collider.emplace();
    collider.isTrigger = true;
    collider.continuousTrigger = true;
    collider.triggerLayers = 0x80000001u;
    auto crossing = cue::Scene::create(sensor);
    CHECK(crossing.has_value());
    auto crossingText = crossing.try_value()->serialize();
    CHECK(crossingText.has_value() && crossingText.try_value()->starts_with("formatVersion=24\n"));
    auto restoredCrossing = cue::Scene::parse(*crossingText.try_value());
    CHECK(restoredCrossing.has_value() && restoredCrossing.try_value()->descriptor().objects.front().collider == collider);
    auto sensorPrefab = cue::Prefab::create(sensor);
    CHECK(sensorPrefab.has_value());
    auto sensorText = sensorPrefab.try_value()->serialize();
    CHECK(sensorText.has_value() && sensorText.try_value()->starts_with("prefabVersion=17\n"));
    auto restoredSensor = cue::Prefab::parse(*sensorText.try_value());
    CHECK(restoredSensor.has_value() &&
          restoredSensor.try_value()->objects().descriptor().objects.front().collider == collider);

    // 既定値から変更したときだけ拡張形式に移る。Mixer は Scene、空間の設定は Prefab にも保持する
    auto spatial = descriptor;
    auto &settings = spatial.objects.front().audioSource->settings;
    settings = {cue::AudioBus::Sfx, true, true, 2.0f, 40.0f, 0.5f, 2.0f};
    auto spatialPrefab = cue::Prefab::create(spatial);
    CHECK(spatialPrefab.has_value());
    auto encoded = spatialPrefab.try_value()->serialize();
    CHECK(encoded.has_value() && encoded.try_value()->starts_with("prefabVersion=17\n"));
    auto decoded = cue::Prefab::parse(*encoded.try_value());
    CHECK(decoded.has_value() &&
          decoded.try_value()->objects().descriptor().objects.front().audioSource->settings == settings);
    spatial.audioMixer = {{0.4f, 0.6f, 0.8f}, {false, false, true}, false, true};
    auto mixed = cue::Scene::create(spatial);
    CHECK(mixed.has_value());
    auto mixedText = mixed.try_value()->serialize();
    CHECK(mixedText.has_value() && mixedText.try_value()->starts_with("formatVersion=24\n"));
    auto roundTrip = cue::Scene::parse(*mixedText.try_value());
    CHECK(roundTrip.has_value() && roundTrip.try_value()->descriptor().audioMixer == spatial.audioMixer &&
          roundTrip.try_value()->descriptor().objects.front().audioSource->settings == settings);
    spatial.audioMixer.bgmToSfx = true;
    CHECK(!cue::Scene::create(spatial).has_value());
    spatial.audioMixer.bgmToSfx = false;
    settings.maxDistance = settings.minDistance;
    CHECK(!cue::Scene::create(spatial).has_value());

    // Editor で音源の取り込み前に空の Component を保存できるようにする
    descriptor.objects.front().audioSource.emplace();
    auto withEmpty = cue::Scene::create(std::move(descriptor));
    CHECK(withEmpty.has_value());
    auto emptyText = withEmpty.try_value()->serialize();
    CHECK(emptyText.has_value());
    auto emptyAudio = cue::Scene::parse(*emptyText.try_value());
    CHECK(emptyAudio.has_value() &&
          emptyAudio.try_value()->descriptor().objects.front().audioSource == cue::SceneAudioSourceDescriptor{});
    return true;
}

/// @brief Effect 参照を Scene / Prefab で復元し、World の経過時間だけを描画 Snapshot へ渡す
bool verify_effect_schema()
{
    constexpr std::string_view k_effectId = "6c83dfb8-5e7f-48f5-a947-2b2e0924a9f1";
    auto source = cue::Scene::parse(cue::tests::k_sceneText);
    CHECK(source.has_value());
    auto descriptor = source.try_value()->descriptor();
    descriptor.objects.front().effect = cue::SceneEffectDescriptor{std::string(k_effectId), true};
    auto scene = cue::Scene::create(descriptor);
    CHECK(scene.has_value() && scene.try_value()->descriptor().formatVersion == 17);
    auto text = scene.try_value()->serialize();
    CHECK(text.has_value() && text.try_value()->starts_with("formatVersion=17\n"));
    auto restored = cue::Scene::parse(*text.try_value());
    CHECK(restored.has_value() && restored.try_value()->descriptor().objects.front().effect ==
          descriptor.objects.front().effect);
    // Cook 済み Scene と Prefab も本文と索引の Effect ID が一致するときだけ公開する
    auto sceneId = cue::AssetId::parse(descriptor.sceneId, cue::AssetKind::Scene);
    auto effectId = cue::AssetId::parse(k_effectId, cue::AssetKind::Effect);
    CHECK(sceneId.has_value() && effectId.has_value());
    const auto sceneBytes = std::as_bytes(std::span{*text.try_value()});
    const std::array dependencies{*effectId.try_value()};
    CHECK(cue::Scene::parse_packed(sceneBytes, *sceneId.try_value(), dependencies).has_value());
    CHECK(!cue::Scene::parse_packed(sceneBytes, *sceneId.try_value(), {}).has_value());
    auto oldVersion = *text.try_value();
    oldVersion.replace(0, std::string_view("formatVersion=17").size(), "formatVersion=16");
    CHECK(!cue::Scene::parse(oldVersion).has_value());
    auto missingAutoplay = *text.try_value();
    const auto autoplay = missingAutoplay.find("effect.playOnStart=true\n");
    CHECK(autoplay != std::string::npos);
    missingAutoplay.erase(autoplay, std::string_view("effect.playOnStart=true\n").size());
    CHECK(!cue::Scene::parse(missingAutoplay).has_value());

    auto prefab = cue::Prefab::create(descriptor);
    CHECK(prefab.has_value());
    auto prefabText = prefab.try_value()->serialize();
    CHECK(prefabText.has_value() && prefabText.try_value()->starts_with("prefabVersion=13\n"));
    CHECK(cue::Prefab::parse(*prefabText.try_value()).has_value());
    const auto prefabBytes = std::as_bytes(std::span{*prefabText.try_value()});
    cue::PrefabResource prefabResource{descriptor.sceneId, {prefabBytes.begin(), prefabBytes.end()}, {}};
    CHECK(!cue::Prefab::parse_resource(prefabResource).has_value());
    prefabResource.dependencies.push_back(effectId.take_value());
    CHECK(cue::Prefab::parse_resource(prefabResource).has_value());
    prefabText.try_value()->replace(0, std::string_view("prefabVersion=13").size(), "prefabVersion=12");
    CHECK(!cue::Prefab::parse(*prefabText.try_value()).has_value());

    auto worldResult = cue::World::create();
    CHECK(worldResult.has_value());
    auto world = worldResult.take_value();
    auto instance = cue::instantiate_scene(*scene.try_value(), *world);
    CHECK(instance.has_value() && world->initialize().has_value());
    auto entity = world->find_by_id(*instance.try_value(), cue::tests::k_cubeId);
    CHECK(entity.has_value());
    auto component = world->get_component<cue::EffectComponent>(*entity.try_value());
    CHECK(component.has_value() && (*component.try_value())->effectAssetId == k_effectId);
    unsigned resolved = 0;
    std::array<cue::EffectEmitterDesc, 2> emitters;
    emitters[0].count = 5;
    emitters[0].lifetime = 0.25f;
    emitters[1].count = 10;
    emitters[1].lifetime = 1.0f;
    emitters[1].playback.startDelay = 0.15f;
    emitters[1].blendMode = cue::EffectBlendMode::Alpha;
    emitters[1].renderMode = cue::EffectRenderMode::Mesh;
    emitters[1].modelAssetId = "f149fddd-d27b-4fd4-9ebe-48a220f7ff40";
    emitters[1].materialAssetId = "d35cc395-7476-480e-9f8b-914fecebf70f";
    const cue::effectEmitterResolver lookup = [&](std::string_view a_id)
        -> cue::Result<std::span<const cue::EffectEmitterDesc>>
    {
        using emittersResult = cue::Result<std::span<const cue::EffectEmitterDesc>>;
        ++resolved;
        if (a_id != k_effectId)
        {
            return emittersResult::failure({cue::ErrorCategory::InvalidArgument, "EffectTest.asset_id"});
        }
        return emittersResult::success(emitters);
    };
    auto snapshot = cue::extract_render_scene(*world, false, cue::SceneCameraSource::Preview,
                                              std::nullopt, std::nullopt, lookup);
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.size() == 2 &&
          snapshot.try_value()->effectEmitters.front().origin == cue::math::float3{1.0f, 2.0f, 3.0f} &&
          snapshot.try_value()->effectEmitters.front().count == 5 &&
          snapshot.try_value()->effectEmitters.front().blendMode == cue::EffectBlendMode::Additive &&
          snapshot.try_value()->effectEmitters.back().count == 10 &&
          snapshot.try_value()->effectEmitters.back().blendMode == cue::EffectBlendMode::Alpha &&
          snapshot.try_value()->effectEmitters.back().modelAssetId == emitters[1].modelAssetId &&
          snapshot.try_value()->effectEmitters.back().materialAssetId == emitters[1].materialAssetId &&
          snapshot.try_value()->effectEmitters.back().playback.startDelay == 0.15f &&
          snapshot.try_value()->effectEmitters.front().seed != snapshot.try_value()->effectEmitters.back().seed &&
          resolved == 1);
    (*component.try_value())->ageSeconds = 0.75f;
    snapshot = cue::extract_render_scene(*world, false, cue::SceneCameraSource::Preview,
                                         std::nullopt, std::nullopt, lookup);
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.size() == 1 &&
          snapshot.try_value()->effectEmitters.front().ageSeconds == 0.75f &&
          snapshot.try_value()->effectEmitters.front().count == 10 && resolved == 2);
    (*component.try_value())->ageSeconds = 2.0f;
    snapshot = cue::extract_render_scene(*world, false, cue::SceneCameraSource::Preview,
                                         std::nullopt, std::nullopt, lookup);
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.empty());
    CHECK(world->shutdown().has_value());

    // 1 つずつは有効な Asset でも複数 Scene の合計が上限を超える場合がある
    auto combined = cue::World::create();
    CHECK(combined.has_value());
    auto sharedWorld = combined.take_value();
    for (unsigned index = 0; index < 5; ++index)
    {
        CHECK(cue::instantiate_scene(*scene.try_value(), *sharedWorld).has_value());
    }
    CHECK(sharedWorld->initialize().has_value());
    std::vector<cue::EffectEmitterDesc> definitions(1);
    definitions.front().count = cue::k_maxEffectParticleCount;
    const auto sharedLookup = [&](std::string_view)
    {
        return cue::Result<std::span<const cue::EffectEmitterDesc>>::success(
            std::span<const cue::EffectEmitterDesc>{definitions});
    };
    snapshot = cue::extract_render_scene(*sharedWorld, false, cue::SceneCameraSource::Preview, std::nullopt,
                                         std::nullopt, sharedLookup);
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.size() == 4 &&
          snapshot.try_value()->skippedEffectEmitters == 1);
    definitions.assign(26, cue::EffectEmitterDesc{});
    snapshot = cue::extract_render_scene(*sharedWorld, false, cue::SceneCameraSource::Preview, std::nullopt,
                                         std::nullopt, sharedLookup);
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.size() == 128 &&
          snapshot.try_value()->skippedEffectEmitters == 2);
    definitions.resize(1);
    snapshot = cue::extract_render_scene(*sharedWorld, false, cue::SceneCameraSource::Preview, std::nullopt,
                                         std::nullopt, sharedLookup);
    CHECK(snapshot.has_value() && snapshot.try_value()->effectEmitters.size() == 5 &&
          snapshot.try_value()->skippedEffectEmitters == 0);
    CHECK(sharedWorld->shutdown().has_value());
    return true;
}
/// @brief 保存された Canvas の配置、画像の Pack 依存、Checkbox と Slider の入力を確認する
bool verify_authored_game_ui()
{
    auto scene = cue::Scene::parse(cue::tests::k_sceneText);
    CHECK(scene.has_value());
    auto descriptor = scene.try_value()->descriptor();
    auto &canvas = descriptor.objects[0];
    canvas.gameUi = cue::GameUiElement{};
    canvas.gameUi->kind = cue::GameUiElementKind::Canvas;
    canvas.gameUi->size = {1.0f, 1.0f};
    canvas.gameUi->childLayout = cue::GameUiChildLayout::Vertical;
    constexpr auto textureId = "042c7dd9-b917-4ed2-b113-d8c1138abf00";
    const auto parentId = canvas.objectId;
    const auto append = [&](std::string a_id, cue::GameUiElementKind a_kind)
    {
        cue::SceneObjectDescriptor object;
        object.objectId = std::move(a_id);
        object.name = "Widget";
        object.parentObjectId = parentId;
        object.gameUi = cue::GameUiElement{};
        object.gameUi->kind = a_kind;
        if (a_kind == cue::GameUiElementKind::Image)
        {
            object.gameUi->textureAssetId = textureId;
        }
        descriptor.objects.push_back(std::move(object));
    };
    append("a37567ef-d26a-4028-9e87-021db2fbf929", cue::GameUiElementKind::Checkbox);
    const std::string longLabel(1024, 'A');
    descriptor.objects.back().gameUi->text = longLabel;
    auto tooLong = descriptor;
    tooLong.objects.back().gameUi->text += '!';
    CHECK(!cue::Scene::create(std::move(tooLong)).has_value());
    append("24e09bd3-c719-49a0-8f28-662d9446357a", cue::GameUiElementKind::Slider);
    append("eaca574a-09e3-4610-852c-c432d0fce6b3", cue::GameUiElementKind::Image);
    auto prepared = cue::Scene::create(std::move(descriptor));
    CHECK(prepared.has_value() && prepared.try_value()->descriptor().formatVersion == 21u);
    auto encoded = prepared.try_value()->serialize();
    auto id = cue::AssetId::parse(prepared.try_value()->descriptor().sceneId, cue::AssetKind::Scene);
    auto texture = cue::AssetId::parse(textureId, cue::AssetKind::Texture);
    CHECK(encoded.has_value() && id.has_value() && texture.has_value());
    const auto bytes = std::as_bytes(std::span(*encoded.try_value()));
    CHECK(!cue::Scene::parse_packed(bytes, *id.try_value(), {}).has_value());
    const std::array dependencies{texture.take_value()};
    auto decoded = cue::Scene::parse_packed(bytes, *id.try_value(), dependencies);
    CHECK(decoded.has_value() && decoded.try_value()->descriptor().objects.back().gameUi->textureAssetId == textureId);

    auto created = cue::World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    auto instance = cue::instantiate_scene(*decoded.try_value(), *world);
    CHECK(instance.has_value() && world->initialize().has_value());
    cue::GameInputFrame input{};
    input.isCaptured = input.hasPointerPress = input.hasPointer = true;
    input.buttons[static_cast<std::size_t>(cue::GameMouseButton::Left)] = cue::k_inputDown | cue::k_inputPressed;
    input.pointerX = input.pointerPressX = 0.75f;
    input.pointerY = input.pointerPressY = 0.1f;
    std::optional<cue::EntityHandle> capture;
    auto clicked = cue::update_game_ui(*world, input, capture);
    CHECK(clicked.has_value() && *clicked.try_value() && !capture);
    auto widgets = cue::extract_game_ui(*world);
    CHECK(widgets.has_value() && widgets.try_value()->size() == 3);
    CHECK((*widgets.try_value())[0].kind == cue::GameUiKind::Checkbox && (*widgets.try_value())[0].fraction == 1.0f &&
          (*widgets.try_value())[0].text == longLabel);
    input.pointerY = input.pointerPressY = 0.5f;
    clicked = cue::update_game_ui(*world, input, capture);
    widgets = cue::extract_game_ui(*world);
    CHECK(clicked.has_value() && *clicked.try_value() && capture && widgets.has_value());
    CHECK((*widgets.try_value())[1].kind == cue::GameUiKind::Slider &&
          std::abs((*widgets.try_value())[1].fraction - 0.75f) < 0.0001f);
    CHECK((*widgets.try_value())[2].kind == cue::GameUiKind::Image &&
          (*widgets.try_value())[2].textureAssetId == textureId);
    // マウスを離して Tab でチェックボックスへ。決定、スライダー変更、逆順移動もゲーム操作へ漏らさない
    cue::GameUiFocus focus;
    const auto key = [&](cue::GameKey a_key, bool a_reverse = false)
    {
        input = {};
        input.isCaptured = true;
        input.keys[static_cast<std::size_t>(a_key)] = cue::k_inputPressed | cue::k_inputReleased;
        if (a_reverse)
        {
            input.keys[static_cast<std::size_t>(cue::GameKey::LeftShift)] = cue::k_inputDown;
        }
        auto result = cue::update_game_ui(*world, input, capture, nullptr, &focus);
        focus.filter(input);
        return result.has_value() && !*result.try_value() && !input.was_pressed(a_key) && !input.was_released(a_key);
    };
    CHECK(key(cue::GameKey::Tab) && key(cue::GameKey::Space));
    widgets = cue::extract_game_ui(*world);
    CHECK(widgets.has_value() && (*widgets.try_value())[0].fraction == 0.0f);
    CHECK(key(cue::GameKey::Tab) && key(cue::GameKey::Right));
    widgets = cue::extract_game_ui(*world);
    CHECK(widgets.has_value() && std::abs((*widgets.try_value())[1].fraction - 0.8f) < 0.0001f);
    CHECK(key(cue::GameKey::Tab, true) && key(cue::GameKey::Enter));
    input.didReset = true;
    CHECK(cue::update_game_ui(*world, input, capture, nullptr, &focus).has_value() && !focus.selected);
    widgets = cue::extract_game_ui(*world);
    CHECK(widgets.has_value() && (*widgets.try_value())[0].fraction == 1.0f);
    CHECK(world->shutdown().has_value());
    return true;
}
} // namespace

/// @brief Scene の描画 Component と World への実体化を Renderer なしで確認する
int main()
{
    return verify_components() && verify_locomotion_schema() && verify_skybox_schema() && verify_lighting_schema() && verify_directional_light_schema() &&
        verify_spot_light_schema() && verify_audio_source_schema() && verify_effect_schema() &&
        verify_authored_game_ui() ? 0 : 1;
}

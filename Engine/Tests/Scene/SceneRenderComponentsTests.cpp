#include <SceneRuntime/RenderSceneExtraction.h>
#include <SceneRuntime/SceneInstantiation.h>

#include <array>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/AssetId.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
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
    auto prefab = cue::Prefab::create(std::move(descriptor));
    CHECK(prefab.has_value());
    auto prefabText = prefab.try_value()->serialize();
    CHECK(prefabText.has_value() && prefabText.try_value()->starts_with("prefabVersion=4\n"));
    auto restoredPrefab = cue::Prefab::parse(*prefabText.try_value());
    CHECK(restoredPrefab.has_value() &&
          restoredPrefab.try_value()->objects().descriptor().objects.front().pointLight == point);
    auto oldPrefab = prefabText.take_value();
    oldPrefab[std::string_view("prefabVersion=").size()] = '3';
    CHECK(!cue::Prefab::parse(oldPrefab).has_value());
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
    auto prefab = cue::Prefab::create(std::move(descriptor));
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
} // namespace

/// @brief Scene の描画 Component と World への実体化を Renderer なしで確認する
int main()
{
    return verify_components() && verify_lighting_schema() && verify_directional_light_schema() &&
        verify_audio_source_schema() ? 0 : 1;
}

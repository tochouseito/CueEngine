#include <SceneRuntime/SceneInstantiation.h>

#include <array>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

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
    auto persisted = imported.try_value()->serialize();
    CHECK(persisted.has_value());
    auto reloaded = cue::Scene::parse(*persisted.try_value());
    CHECK(reloaded.has_value() && reloaded.try_value()->descriptor().objects[0].mesh &&
          reloaded.try_value()->descriptor().objects[0].mesh->assetId == modelId);
    auto importedWorld = cue::World::create();
    CHECK(importedWorld.has_value());
    world = importedWorld.take_value();
    auto modelInstance = cue::instantiate_scene(*reloaded.try_value(), *world);
    CHECK(modelInstance.has_value() && world->initialize().has_value());
    auto model = world->find_by_id(*modelInstance.try_value(), cue::tests::k_cubeId);
    CHECK(model.has_value());
    auto modelMesh = world->get_component<cue::MeshRendererComponent>(*model.try_value());
    CHECK(modelMesh.has_value() && (*modelMesh.try_value())->mesh_id() == modelId);
    CHECK(world->shutdown().has_value());
    return true;
}
} // namespace

/// @brief Scene の描画 Component と World への実体化を Renderer なしで確認する
int main()
{
    return verify_components() ? 0 : 1;
}

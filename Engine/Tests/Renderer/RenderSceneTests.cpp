#include <SceneRuntime/RenderSceneExtraction.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>

#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <SceneRuntime/SceneInstantiation.h>

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "RenderScene test line %d\n", __LINE__);                                              \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

/// @brief 旧形式の空の World は Camera がなくても Clear のみの Snapshot を作れる
bool verify_empty()
{
    auto created = cue::World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    CHECK(world->initialize().has_value());
    auto snapshot = cue::extract_render_scene(*world);
    CHECK(snapshot.has_value() && snapshot.try_value()->objects.empty() && !snapshot.try_value()->camera);
    CHECK(world->shutdown().has_value());
    return true;
}

/// @brief Scene 実体化・Camera 数の検証・Frame 所有値の独立性と Owner 制約を確認する
bool verify_extraction()
{
    cue::SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Render Scene";
    cue::SceneObjectDescriptor cube;
    cube.objectId = "9a00d731-7759-424c-9ade-fd086d624551";
    cube.name = "Cube";
    cube.transform = cue::math::floatTransform{};
    cube.mesh = cue::SceneMeshDescriptor{};
    cue::SceneObjectDescriptor camera;
    camera.objectId = "35f6ad62-88f0-49dc-b067-f318c116eb61";
    camera.name = "Camera";
    camera.transform = cue::math::floatTransform{};
    camera.transform->position.z = 3;
    camera.camera = cue::SceneCameraDescriptor{};
    descriptor.objects = {cube, camera};
    auto scene = cue::Scene::create(std::move(descriptor));
    auto created = cue::World::create();
    CHECK(scene.has_value() && created.has_value());
    auto world = created.take_value();
    auto instance = cue::instantiate_scene(*scene.try_value(), *world);
    CHECK(instance.has_value() && world->initialize().has_value());
    auto snapshot = cue::extract_render_scene(*world);
    CHECK(snapshot.has_value() && snapshot.try_value()->camera && snapshot.try_value()->objects.size() == 1);
    CHECK(snapshot.try_value()->objectIds.empty());
    CHECK(snapshot.try_value()->objects[0].meshId == cue::k_cubeMeshId &&
          snapshot.try_value()->objects[0].world == cue::math::float4x4::identity());
    auto origin = cue::math::transform_point(cue::math::float3{}, snapshot.try_value()->camera->view);
    CHECK(origin.has_value() && origin.try_value()->z == -3);
    CHECK(snapshot.try_value()->camera->nearClip == 0.1f);
    auto independent = snapshot.take_value();
    auto editorSnapshot = cue::extract_render_scene(*world, true);
    CHECK(editorSnapshot.has_value() && editorSnapshot.try_value()->objectIds.size() == 1 &&
          editorSnapshot.try_value()->objectIds.front() == cube.objectId);

    auto cubeEntity = world->find_by_id(*instance.try_value(), cube.objectId);
    auto cameraEntity = world->find_by_id(*instance.try_value(), camera.objectId);
    CHECK(cubeEntity.has_value() && cameraEntity.has_value());
    auto noMain = cue::extract_render_scene(*world, false, cue::SceneCameraSource::Main);
    CHECK(noMain.has_value() && !noMain.try_value()->camera && noMain.try_value()->objects.size() == 1);
    CHECK(world->set_main_camera(*cameraEntity.try_value()).has_value());
    CHECK(!world->set_main_camera(*cubeEntity.try_value()).has_value());
    const auto originalMain = world->main_camera();
    CHECK(originalMain.has_value() && *originalMain.try_value() == *cameraEntity.try_value());
    auto transform = world->get_component<cue::TransformComponent>(*cubeEntity.try_value());
    CHECK(transform.has_value());
    auto moved = (*transform.try_value())->local();
    moved.position.x = 5;
    CHECK((*transform.try_value())->set_local(moved).has_value());
    CHECK(!cue::extract_render_scene(*world).has_value());
    CHECK(world->update(std::chrono::nanoseconds{1}).has_value());
    auto next = cue::extract_render_scene(*world);
    CHECK(next.has_value() && next.try_value()->objects[0].world.values[3][0] == 5 &&
          independent.objects[0].world.values[3][0] == 0);

    auto cameraTransform = world->get_component<cue::TransformComponent>(*cameraEntity.try_value());
    CHECK(cameraTransform.has_value());
    auto cameraMoved = (*cameraTransform.try_value())->local();
    cameraMoved.position.x = 1;
    CHECK((*cameraTransform.try_value())->set_local(cameraMoved).has_value());
    CHECK(!cue::extract_render_scene(*world).has_value());
    CHECK(world->update(std::chrono::nanoseconds{1}).has_value());
    auto nextCamera = cue::extract_render_scene(*world);
    CHECK(nextCamera.has_value() && nextCamera.try_value()->camera->view.values[3][0] == -1 &&
          independent.camera->view.values[3][0] == 0);

    CHECK(world->set_active(*cameraEntity.try_value(), false).has_value());
    auto missing = cue::extract_render_scene(*world, false, cue::SceneCameraSource::Main);
    CHECK(missing.has_value() && !missing.try_value()->camera);
    CHECK(world->set_active(*cameraEntity.try_value(), true).has_value());
    auto extra = world->create_entity(*instance.try_value(), "extra-camera", "Extra Camera");
    CHECK(extra.has_value());
    CHECK(world->add_component<cue::TransformComponent>(*extra.try_value()).has_value());
    CHECK(world->add_component<cue::CameraComponent>(*extra.try_value()).has_value());
    CHECK(world->update(std::chrono::nanoseconds{1}).has_value());
    auto duplicated = cue::extract_render_scene(*world, false, cue::SceneCameraSource::Main);
    CHECK(duplicated.has_value() && !duplicated.try_value()->camera);
    CHECK(world->set_main_camera(*extra.try_value()).has_value());
    auto selected = cue::extract_render_scene(*world, false, cue::SceneCameraSource::Main);
    CHECK(selected.has_value() && selected.try_value()->camera &&
          selected.try_value()->camera->view.values[3][0] == 0);
    CHECK(world->destroy_entity(*extra.try_value()).has_value());
    CHECK(world->update(std::chrono::nanoseconds{1}).has_value());
    const auto removedMain = world->main_camera();
    CHECK(removedMain.has_value() && !removedMain.try_value()->has_value());
    CHECK(cue::extract_render_scene(*world).has_value());
    bool rejected = false;
    std::thread other(
        [&]
        {
            auto result = cue::extract_render_scene(*world);
            rejected = !result.has_value() && result.try_error()->category == cue::ErrorCategory::WrongThread;
        });
    other.join();
    CHECK(rejected && world->update(std::chrono::nanoseconds{1}).has_value());
    CHECK(world->shutdown().has_value());
    // World の破棄後にも行列と Asset ID を所有し続ける
    world.reset();
    CHECK(independent.objects[0].meshId == cue::k_cubeMeshId && independent.camera->view.values[3][2] == -3);
    return true;
}
/// @brief 描画対象が疎な World でも Camera と Mesh の値および順序が Slot 基準で一致する
bool verify_sparse_snapshot()
{
    auto created = cue::World::create();
    CHECK(created.has_value());
    auto &world = **created.try_value();
    const auto scene = world.create_scene_instance("Sparse Render Scene");
    CHECK(scene.has_value());
    std::array<cue::EntityHandle, 24> entities{};
    for (std::size_t index = 0; index < entities.size(); ++index)
    {
        auto entity = world.create_entity(*scene.try_value(), std::to_string(index), "Fixture");
        CHECK(entity.has_value());
        entities[index] = entity.take_value();
    }
    auto cameraTransform = world.add_component<cue::TransformComponent>(entities[7]);
    CHECK(cameraTransform.has_value() && world.add_component<cue::CameraComponent>(entities[7]).has_value());
    cue::math::floatTransform view;
    view.position.z = 3;
    CHECK((*cameraTransform.try_value())->set_local(view).has_value());
    // Component の追加順と複数の Archetype による列挙順の違いを検出する
    for (const auto index : {18u, 12u, 3u})
    {
        auto transform = world.add_component<cue::TransformComponent>(entities[index]);
        auto mesh = world.add_component<cue::MeshRendererComponent>(entities[index]);
        CHECK(transform.has_value() && mesh.has_value());
        cue::math::floatTransform local;
        local.position.x = static_cast<float>(index);
        CHECK((*transform.try_value())->set_local(local).has_value());
        (*mesh.try_value())->set_active(index != 12);
    }
    const auto inactiveCamera = world.add_component<cue::CameraComponent>(entities[18]);
    CHECK(inactiveCamera.has_value());
    (*inactiveCamera.try_value())->set_active(false);
    CHECK(world.initialize().has_value());

    const auto snapshot = cue::extract_render_scene(world);
    CHECK(snapshot.has_value() && snapshot.try_value()->camera && snapshot.try_value()->objects.size() == 2);
    CHECK(snapshot.try_value()->camera->view.values[3][2] == -3);
    CHECK(snapshot.try_value()->objects[0].world.values[3][0] == 3 &&
          snapshot.try_value()->objects[0].meshId == cue::k_cubeMeshId);
    CHECK(snapshot.try_value()->objects[1].world.values[3][0] == 18 &&
          snapshot.try_value()->objects[1].meshId == cue::k_cubeMeshId);
    CHECK(world.shutdown().has_value());
    return true;
}

/// @brief 階層の回転で平行光を向け、位置や Scale の変更、他のライトとの共存、非アクティブ化を確認する
bool verify_directional_light_extraction()
{
    cue::SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Directional light extraction";
    const auto quarterTurn = cue::math::rotation_axis_angle(cue::math::float3{0.0f, 1.0f, 0.0f},
                                                           cue::math::degrees_to_radians(90.0f));
    CHECK(quarterTurn.has_value());
    cue::SceneObjectDescriptor parent;
    parent.objectId = "9a00d731-7759-424c-9ade-fd086d624551";
    parent.name = "Parent with point light";
    parent.transform = cue::math::floatTransform{{9.0f, -3.0f, 7.0f}, *quarterTurn.try_value(), {2.0f, 3.0f, 4.0f}};
    parent.pointLight = cue::ScenePointLightDescriptor{};
    cue::SceneObjectDescriptor sun;
    sun.objectId = "35f6ad62-88f0-49dc-b067-f318c116eb61";
    sun.name = "Child directional light";
    sun.parentObjectId = parent.objectId;
    sun.transform = cue::math::floatTransform{{1.0f, 2.0f, 3.0f}, {}, {5.0f, 6.0f, 7.0f}};
    sun.directionalLight = cue::SceneDirectionalLightDescriptor{{0.5f, 0.25f, 1.0f}, 0.75f};
    cue::SceneObjectDescriptor fill;
    fill.objectId = "23edb2c5-a547-445d-99d1-50600565525c";
    fill.name = "Root directional light";
    fill.directionalLight = cue::SceneDirectionalLightDescriptor{};
    descriptor.objects = {parent, sun, fill};
    auto scene = cue::Scene::create(std::move(descriptor));
    auto created = cue::World::create();
    CHECK(scene.has_value() && created.has_value());
    auto &world = **created.try_value();
    auto instance = cue::instantiate_scene(*scene.try_value(), world);
    CHECK(instance.has_value() && world.initialize().has_value());
    auto snapshot = cue::extract_render_scene(world);
    CHECK(snapshot.has_value() && snapshot.try_value()->directionalLights.size() == 2 &&
          snapshot.try_value()->pointLights.size() == 1);
    const auto &lights = snapshot.try_value()->directionalLights;
    CHECK(cue::is_valid_render_directional_light(lights[0]) && lights[0].color == sun.directionalLight->color &&
          lights[0].intensity == sun.directionalLight->intensity);
    CHECK(std::abs(lights[0].direction.x + 1.0f) <= 1.0e-5f && std::abs(lights[0].direction.y) <= 1.0e-5f &&
          std::abs(lights[0].direction.z) <= 1.0e-5f);
    CHECK(lights[1].direction == cue::math::float3{0.0f, 0.0f, -1.0f});
    auto child = world.find_by_id(*instance.try_value(), sun.objectId);
    CHECK(child.has_value() && world.set_active(*child.try_value(), false).has_value());
    auto filtered = cue::extract_render_scene(world);
    CHECK(filtered.has_value() && filtered.try_value()->directionalLights.size() == 1 &&
          filtered.try_value()->directionalLights.front().direction == lights[1].direction &&
          filtered.try_value()->pointLights.size() == 1);
    CHECK(world.shutdown().has_value());
    return true;
}

/// @brief 旧上限を超える点光源を保存データから実体化し、最後のライトまで抽出する
bool verify_many_point_lights()
{
    constexpr auto k_lightCount = 5'000u;
    cue::SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Many point lights";
    descriptor.objects.reserve(k_lightCount);
    for (unsigned index = 0; index < k_lightCount; ++index)
    {
        char id[37]{};
        std::snprintf(id, sizeof(id), "1b5431df-f371-43a3-b8d4-%012x", index);
        cue::SceneObjectDescriptor object;
        object.objectId = id;
        object.name = "Point light";
        object.transform = cue::math::floatTransform{{static_cast<float>(index), 0.0f, 0.0f}};
        object.pointLight = cue::ScenePointLightDescriptor{};
        descriptor.objects.push_back(std::move(object));
    }
    auto scene = cue::Scene::create(std::move(descriptor));
    CHECK(scene.has_value());
    auto serialized = scene.try_value()->serialize();
    CHECK(serialized.has_value());
    auto loaded = cue::Scene::parse(*serialized.try_value());
    auto created = cue::World::create();
    CHECK(loaded.has_value() && created.has_value());
    auto &world = **created.try_value();
    const auto instance = cue::instantiate_scene(*loaded.try_value(), world);
    CHECK(instance.has_value() && world.initialize().has_value());
    const auto snapshot = cue::extract_render_scene(world);
    CHECK(snapshot.has_value() && snapshot.try_value()->pointLights.size() == k_lightCount);
    CHECK(snapshot.try_value()->pointLights.back().position.x == static_cast<float>(k_lightCount - 1));
    CHECK(world.shutdown().has_value());
    return true;
}
} // namespace

/// @brief World の抽出境界と Snapshot の値所有を GPU なしで検証する
int main()
{
    return verify_empty() && verify_extraction() && verify_sparse_snapshot() && verify_directional_light_extraction() &&
               verify_many_point_lights()
               ? 0
               : 1;
}

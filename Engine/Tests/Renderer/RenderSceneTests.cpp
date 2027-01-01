#include <SceneRuntime/RenderSceneExtraction.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <thread>

#include <Runtime/CameraScreen.h>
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

/// @brief 描画用の行列で照準の光線上の点を投影し、切り替え中も画面位置が一致することを確認する
bool verify_camera_frame(cue::World &a_world, cue::EntityHandle a_target, float a_x, float a_yaw, float a_fov)
{
    using namespace cue;
    constexpr float k_aspect = 16.0f / 9.0f;
    const auto target = a_world.main_camera();
    CHECK(target.has_value() && *target.try_value() == a_target);
    const auto snapshot = extract_render_scene(a_world, false, SceneCameraSource::Main);
    CHECK(snapshot.has_value() && snapshot.try_value()->camera);
    const auto &camera = *snapshot.try_value()->camera;
    CHECK(std::abs(camera.verticalFovRadians - math::degrees_to_radians(a_fov)) < 1e-5f);
    auto projection = math::perspective_rh_zo(camera.verticalFovRadians, k_aspect, camera.nearClip, camera.farClip);
    auto screen = CameraScreen::from_main_camera(a_world, k_aspect);
    CHECK(projection.has_value() && screen.has_value());
    const auto vp = camera.view * projection.take_value();
    const auto center = screen.try_value()->screen_point_to_ray({0.5f, 0.5f});
    CHECK(center.isValid && std::abs(center.origin.x - a_x) < 1e-5f);
    const auto angle = math::degrees_to_radians(a_yaw);
    CHECK(math::nearly_equal(center.direction, math::float3{-std::sin(angle), 0, -std::cos(angle)}, 1e-5f));
    for (const auto uv : std::array{math::float2{0.5f, 0.5f}, math::float2{0.15f, 0.8f}})
    {
        const auto ray = screen.try_value()->screen_point_to_ray(uv);
        CHECK(ray.isValid);
        const auto point = ray.origin + ray.direction * 5.0f;
        const auto ndc = math::transform_point(point, vp);
        const auto pixel = screen.try_value()->world_to_screen_point(point);
        CHECK(ndc.has_value() && pixel.isValid && pixel.isInFrustum);
        CHECK(math::length(pixel.position - uv) < 1e-5f);
        CHECK(std::abs(ndc.try_value()->x - (uv.x * 2 - 1)) < 1e-5f);
        CHECK(std::abs(ndc.try_value()->y - (1 - uv.y * 2)) < 1e-5f);
    }
    return true;
}

/// @brief 移動中の切り替え・割り込み・参照の失効を同じ World 内で検証する
bool verify_camera_blend()
{
    using namespace cue;
    using namespace std::chrono_literals;
    auto created = World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    auto scene = world->create_scene_instance("Blend");
    CHECK(scene.has_value());
    auto first = world->create_entity(*scene.try_value(), "first", "First");
    auto second = world->create_entity(*scene.try_value(), "second", "Second");
    auto third = world->create_entity(*scene.try_value(), "third", "Third");
    auto rig = world->create_entity(*scene.try_value(), "rig", "Rig");
    CHECK(first.has_value() && second.has_value() && third.has_value() && rig.has_value());
    const auto a = first.take_value();
    const auto b = second.take_value();
    const auto c = third.take_value();
    const auto parent = rig.take_value();
    for (const auto id : {a, b, c})
    {
        CHECK(world->add_component<TransformComponent>(id).has_value());
        CHECK(world->add_component<CameraComponent>(id).has_value());
    }
    CHECK(world->add_component<TransformComponent>(parent).has_value());
    CHECK(world->set_parent(b, parent).has_value());
    CHECK(world->initialize().has_value());
    CHECK(world->set_main_camera(a, 1).has_value());
    CHECK(verify_camera_frame(*world, a, 0, 0, 60));
    CHECK(world->set_main_camera(b, 1).has_value());
    CHECK(verify_camera_frame(*world, b, 0, 0, 60));

    // 始点を破棄し、切り替え先の親とレンズを開始後に動かす
    CHECK(world->destroy_entity(a).has_value());
    auto transform = world->get_component<TransformComponent>(parent);
    auto lens = world->get_component<CameraComponent>(b);
    auto turn = math::rotation_euler_xyz(math::float3{0, math::degrees_to_radians(90.0f), 0});
    CHECK(transform.has_value() && lens.has_value() && turn.has_value());
    CHECK(transform.take_value()->set_local({{8, 0, 0}, turn.take_value()}).has_value());
    CHECK(lens.take_value()->set_projection({math::degrees_to_radians(90.0f), 0.3f, 500}).has_value());
    CHECK(world->update(500ms).has_value());
    CHECK(verify_camera_frame(*world, b, 4, 45, 75));
    const auto selected = extract_render_scene(*world, false, SceneCameraSource::Selected, std::nullopt, b);
    CHECK(selected.has_value() && selected.try_value()->camera &&
          selected.try_value()->camera->verticalFovRadians == math::degrees_to_radians(90.0f));
    auto view = world->main_camera_view();
    CHECK(view.has_value() && *view.try_value());
    const auto clip = view.take_value()->projection;
    CHECK(std::abs(clip.nearClip - 0.2f) < 1e-5f && clip.farClip == 750);

    // 途中の視点から別のカメラへ割り込み、不正な要求でもその遷移を継続する
    CHECK(world->set_main_camera(c, 0.5).has_value());
    CHECK(verify_camera_frame(*world, c, 4, 45, 75));
    CHECK(!world->set_main_camera(a, 1).has_value() && !world->set_main_camera(b, -1).has_value());
    CHECK(!world->set_main_camera(b, std::numeric_limits<double>::quiet_NaN()).has_value());
    CHECK(world->update(250ms).has_value() && verify_camera_frame(*world, c, 2, 22.5f, 67.5f));
    CHECK(world->update(250ms).has_value() && verify_camera_frame(*world, c, 0, 0, 60));
    CHECK(world->set_main_camera(b, 0).has_value() && verify_camera_frame(*world, b, 8, 90, 90));

    // 遷移先を破棄しても、まだ生きている元のカメラには戻さない
    CHECK(world->set_main_camera(c, 1).has_value() && world->update(100ms).has_value());
    CHECK(world->destroy_entity(c).has_value() && world->update(1s).has_value());
    auto missing = world->main_camera();
    CHECK(missing.has_value() && !missing.take_value());
    const auto empty = extract_render_scene(*world, false, SceneCameraSource::Main);
    CHECK(empty.has_value() && !empty.try_value()->camera);
    const auto screen = CameraScreen::from_main_camera(*world, 1);
    CHECK(screen.has_value() && !screen.try_value()->screen_point_to_ray({0.5f, 0.5f}).isValid);
    CHECK(world->shutdown().has_value());
    return true;
}

/// @brief 複数の揺れ、停止、切り替えの順序によらず基本姿勢と保存用 Transform を維持する
bool verify_camera_shake()
{
    using namespace cue;
    using namespace std::chrono_literals;
    auto created = World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    auto scene = world->create_scene_instance("Shake");
    CHECK(scene.has_value());
    auto first = world->create_entity(*scene.try_value(), "first", "First");
    auto second = world->create_entity(*scene.try_value(), "second", "Second");
    CHECK(first.has_value() && second.has_value());
    const auto a = first.take_value();
    const auto b = second.take_value();
    for (const auto id : {a, b})
    {
        CHECK(world->add_component<TransformComponent>(id).has_value());
        CHECK(world->add_component<CameraComponent>(id).has_value());
    }
    auto target = world->get_component<TransformComponent>(b);
    auto turn = math::rotation_euler_xyz(math::float3{0, math::degrees_to_radians(90.0f), 0});
    CHECK(target.has_value() && turn.has_value());
    CHECK(target.take_value()->set_local({{8, 0, 0}, turn.take_value()}).has_value());
    CHECK(world->initialize().has_value());
    const CameraShakeSettings hit{{2, 0, 0}, {}, 1, 1, 1};
    auto ignored = world->play_camera_shake(hit);
    CHECK(ignored.has_value() && ignored.take_value() == 0);
    CHECK(world->set_main_camera(a).has_value() && verify_camera_frame(*world, a, 0, 0, 60));

    // 位置は加算し、回転は合成した角度を一度だけ適用する。読み直しても同じ姿勢を返す
    auto firstHit = world->play_camera_shake(hit);
    auto secondHit = world->play_camera_shake({{3, 0, 0}, {0, 10, 0}, 1, 1, 0});
    CHECK(firstHit.has_value() && secondHit.has_value());
    const auto one = firstHit.take_value();
    const auto two = secondHit.take_value();
    CHECK(one > 0 && two > one);
    CHECK(verify_camera_frame(*world, a, 5, 0, 60));
    CHECK(world->update(250ms).has_value() && verify_camera_frame(*world, a, 0, 10, 60));
    CHECK(world->update(250ms).has_value() && verify_camera_frame(*world, a, -4, 0, 60));
    auto base = world->main_camera_base();
    auto saved = world->get_component<const TransformComponent>(a);
    CHECK(base.has_value() && *base.try_value() && base.take_value()->pose.position == math::float3{});
    CHECK(saved.has_value() && saved.take_value()->local().position == math::float3{});
    CHECK(world->stop_camera_shake(two).has_value() && world->stop_camera_shake(two).has_value());
    CHECK(world->stop_camera_shake(0).has_value() && verify_camera_frame(*world, a, -1, 0, 60));
    CHECK(!world->play_camera_shake({{}, {}, 0, 1, 1}).has_value());
    CHECK(!world->play_camera_shake({{}, {}, 1, -1, 1}).has_value());
    CHECK(!world->play_camera_shake({{}, {}, 1, 1, -1}).has_value());
    CHECK(!world->play_camera_shake({{std::numeric_limits<float>::infinity(), 0, 0}, {}, 1, 1, 1}).has_value());
    CHECK(verify_camera_frame(*world, a, -1, 0, 60));
    CHECK(world->update(500ms).has_value() && verify_camera_frame(*world, a, 0, 0, 60));

    // 時間を小分けにした場合も、減衰なしの揺れを指定時刻ぴったりで除去する
    CHECK(world->play_camera_shake({{1, 0, 0}, {}, 1, 1, 0}).has_value());
    for (int tick = 0; tick < 10; ++tick)
    {
        CHECK(world->update(100ms).has_value());
    }
    CHECK(verify_camera_frame(*world, a, 0, 0, 60));

    // 割り込みの始点には揺れを含めず、ブレンドの完了後も新しい揺れは継続する
    CHECK(world->play_camera_shake(hit).has_value());
    CHECK(world->set_main_camera(b, 1).has_value() && verify_camera_frame(*world, b, 0, 0, 60));
    auto next = world->play_camera_shake({{1, 0, 0}, {}, 2, 2, 0});
    CHECK(next.has_value() && next.take_value() > two);
    CHECK(world->stop_camera_shake(one).has_value());
    CHECK(world->update(500ms).has_value());
    auto middle = world->main_camera_view();
    CHECK(middle.has_value() && *middle.try_value() &&
          math::nearly_equal(middle.take_value()->pose.position, math::float3{4.7071068f, 0, -0.7071068f}, 1e-5f));
    CHECK(world->update(500ms).has_value());
    auto end = world->main_camera_view();
    CHECK(end.has_value() && *end.try_value() &&
          math::nearly_equal(end.take_value()->pose.position, math::float3{8, 0, -1}, 1e-5f));
    CHECK(world->play_camera_shake(hit).has_value());
    CHECK(world->stop_camera_shake().has_value() && verify_camera_frame(*world, b, 8, 90, 60));
    CHECK(world->play_camera_shake(hit).has_value());
    CHECK(world->set_active(b, false).has_value() && world->set_active(b, true).has_value());
    CHECK(world->set_main_camera(b).has_value() && verify_camera_frame(*world, b, 8, 90, 60));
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
    return verify_empty() && verify_camera_blend() && verify_camera_shake() && verify_extraction() &&
                   verify_sparse_snapshot() && verify_directional_light_extraction() && verify_many_point_lights()
               ? 0
               : 1;
}

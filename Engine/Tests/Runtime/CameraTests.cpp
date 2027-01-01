#include <Runtime/CameraRailSystem.h>
#include <Runtime/CameraScreen.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/SplineComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>

#include <Foundation/DisplaySettings.h>

namespace
{
#define CUE_RAIL_CHECK(...)                                                                                            \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Camera rail test failed at line %d: %s\n", __LINE__, #__VA_ARGS__);                  \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

/// @brief 縦の小さな閉路を二周以上進め、鉛直・急カーブ・つなぎ目でも姿勢が連続することを確認する
bool check_rail()
{
    using namespace cue;
    using namespace std::chrono_literals;
    auto created = World::create();
    CUE_RAIL_CHECK(created.has_value());
    auto world = created.take_value();
    auto scene = world->create_scene_instance("Rail");
    CUE_RAIL_CHECK(scene.has_value());
    auto path = world->create_entity(*scene.try_value(), "spline", "Spline");
    auto camera = world->create_entity(*scene.try_value(), "camera", "Camera");
    auto target = world->create_entity(*scene.try_value(), "target", "Target");
    CUE_RAIL_CHECK(path.has_value() && camera.has_value() && target.has_value());
    const auto railId = path.take_value();
    const auto cameraId = camera.take_value();
    const auto targetId = target.take_value();
    for (auto id : {railId, cameraId, targetId})
    {
        CUE_RAIL_CHECK(world->add_component<TransformComponent>(id).has_value());
    }
    auto spline = world->add_component<SplineComponent>(railId);
    auto lens = world->add_component<CameraComponent>(cameraId);
    CUE_RAIL_CHECK(spline.has_value() && lens.has_value());
    const auto point = [](math::float3 a_position, math::float3 a_tangent)
    { return SplineControlPoint{a_position, a_tangent, a_tangent, SplineInterpolation::Hermite, 4}; };
    const auto loop = SplineMotion{true, {}};
    auto *curve = spline.take_value();
    CUE_RAIL_CHECK(curve
                       ->set_points({point({0, 0, -1}, {0, 1.6f, 0}), point({0, 1, 0}, {0, 0, 1.6f}),
                                     point({0, 0, 1}, {0, -1.6f, 0}), point({0, -1, 0}, {0, 0, -1.6f})},
                                    true, loop)
                       .has_value());
    auto *component = lens.take_value();
    CUE_RAIL_CHECK(component->set_rail({}, railId).has_value());
    CUE_RAIL_CHECK(world->add_system(std::make_unique<CameraRailSystem>()).has_value());
    CUE_RAIL_CHECK(world->initialize().has_value());
    auto selected = world->main_camera();
    CUE_RAIL_CHECK(selected.has_value() && !selected.take_value());
    math::floatQuaternion previous;
    for (int tick = 0; tick <= 400; ++tick)
    {
        auto current = world->current_world_pose(cameraId);
        auto expected = curve->travel(0, tick * 0.01);
        CUE_RAIL_CHECK(current.has_value() && expected.has_value());
        const auto pose = current.take_value();
        auto forward = math::rotate(pose.rotation, math::float3{0, 0, -1});
        const auto sample = expected.take_value().sample;
        CUE_RAIL_CHECK(math::nearly_equal(pose.position, sample.position, 1e-5f));
        CUE_RAIL_CHECK(forward.has_value() && math::dot(forward.take_value(), sample.tangent) > 0.99999f);
        CUE_RAIL_CHECK(tick == 0 || math::dot(previous, pose.rotation) > 0.99f);
        previous = pose.rotation;
        CUE_RAIL_CHECK(world->update(10ms).has_value());
    }

    // 開路の可変速区間の途中から開始する。注視先は接線より優先し、ロールを累積しない
    CUE_RAIL_CHECK(
        curve->set_points({{{0, 0, 0}}, {{2, 0, 0}, {}, {}, SplineInterpolation::Linear, 4}, {{6, 0, 0}}}).has_value());
    CUE_RAIL_CHECK(!curve->time_at_distance(-1).has_value());
    auto start = curve->time_at_distance(3);
    CUE_RAIL_CHECK(start.has_value() && start.take_value() == 2.25);
    CUE_RAIL_CHECK(component->set_rail({3, 2, {0, 1, 0}, true, 30}, railId, targetId).has_value());
    CUE_RAIL_CHECK(world->update(125ms).has_value());
    auto current = world->current_world_pose(cameraId);
    CUE_RAIL_CHECK(current.has_value() &&
                   math::nearly_equal(current.try_value()->position, math::float3{4, 1, 0}, 1e-5f));
    const auto aim = current.take_value().rotation;
    auto direction = math::rotate(aim, math::float3{0, 0, -1});
    CUE_RAIL_CHECK(direction.has_value() && math::dot(direction.take_value(), math::float3{-4, -1, 0}) > 4.123f);
    // 経路の無効化中に進行しないこと、再開時に注視対象が重なっても回転が保たれることを検証する
    CUE_RAIL_CHECK(world->set_active(railId, false).has_value() && world->update(1s).has_value());
    auto targetTransform = world->get_component<TransformComponent>(targetId);
    CUE_RAIL_CHECK(targetTransform.has_value() &&
                   targetTransform.take_value()->set_local({{4, 1, 0}}).has_value());
    CUE_RAIL_CHECK(world->set_active(railId, true).has_value() && world->update(0ns).has_value());
    auto coincident = world->current_world_pose(cameraId);
    CUE_RAIL_CHECK(coincident.has_value() && math::dot(coincident.try_value()->rotation, aim) > 0.99999f);
    CUE_RAIL_CHECK(world->destroy_entity(targetId).has_value());
    CUE_RAIL_CHECK(world->update(125ms).has_value());
    auto missing = world->current_world_pose(cameraId);
    CUE_RAIL_CHECK(missing.has_value() && missing.try_value()->position.x > 4.99f &&
                   math::dot(missing.try_value()->rotation, aim) > 0.99999f);

    // 接線がゼロの間は直前の向きを保持する。経路がなくなっても Camera と World は動作を続ける
    auto rail = world->get_component<SplineComponent>(railId);
    auto liveCamera = world->get_component<CameraComponent>(cameraId);
    CUE_RAIL_CHECK(rail.has_value() && liveCamera.has_value());
    CUE_RAIL_CHECK(rail.take_value()->set_points({{{1, 2, 3}}, {{1, 2, 3}}}).has_value());
    CUE_RAIL_CHECK(liveCamera.take_value()->set_rail({}, railId).has_value());
    CUE_RAIL_CHECK(world->update(10ms).has_value());
    CUE_RAIL_CHECK(world->destroy_entity(railId).has_value() && world->update(10ms).has_value());
    auto held = world->current_world_pose(cameraId);
    CUE_RAIL_CHECK(held.has_value() && held.try_value()->position == math::float3{1, 2, 3} &&
                   math::dot(held.try_value()->rotation, aim) > 0.99999f);
    return world->shutdown().has_value();
}

#undef CUE_RAIL_CHECK

/// @brief 描画用行列で独立に投影し、復元したレイから元の点までの垂直距離も測る
bool check_projection(cue::World &a_world, cue::EntityHandle a_id, float a_aspect, float &a_screenError,
                      float &a_rayError)
{
    using namespace cue;
    auto transform = a_world.get_component<const TransformComponent>(a_id);
    auto camera = a_world.get_component<const CameraComponent>(a_id);
    auto screen = CameraScreen::from_main_camera(a_world, a_aspect);
    if (!transform.has_value() || !camera.has_value() || !screen.has_value())
    {
        return false;
    }
    const auto pose = transform.take_value()->world_pose();
    auto view = math::view_from_transform(pose);
    auto projection = camera.take_value()->projection_matrix(a_aspect);
    if (!view.has_value() || !projection.has_value())
    {
        return false;
    }
    const auto vp = view.take_value() * projection.take_value();
    const auto mapping = screen.take_value();
    for (const auto uv : std::array{math::float2{0, 0}, math::float2{1, 0}, math::float2{0, 1}, math::float2{1, 1},
                                    math::float2{0.5f, 0.5f}, math::float2{0.75f, 0.25f}, math::float2{-0.3f, 1.2f}})
    {
        const auto ray = mapping.screen_point_to_ray(uv);
        if (!ray.isValid || ray.origin != pose.position || std::abs(math::length(ray.direction) - 1.0f) > 1e-6f)
        {
            return false;
        }
        const auto point = ray.origin + ray.direction * 100.0f;
        const auto output = mapping.world_to_screen_point(point);
        auto ndc = math::transform_point(point, vp);
        const bool inside = uv.x >= 0 && uv.x <= 1 && uv.y >= 0 && uv.y <= 1;
        if (!ndc.has_value() || !output.isValid || output.isInFrustum != inside)
        {
            return false;
        }
        const auto clip = ndc.take_value();
        const math::float2 expected{(1.0f + clip.x) * 0.5f, (1.0f - clip.y) * 0.5f};
        a_screenError =
            (std::max)({a_screenError, math::length(output.position - uv), math::length(output.position - expected)});
        const auto restored = mapping.screen_point_to_ray(output.position);
        const auto delta = point - restored.origin;
        const auto along = math::dot(delta, restored.direction);
        if (!restored.isValid || along <= 0)
        {
            return false;
        }
        a_rayError = (std::max)(a_rayError, math::length(delta - restored.direction * along));
    }
    return true;
}

/// @brief 未選択・クリップ境界・表示比変更・親を動かした直後と同期後の一致を検証する
bool check_camera_screen(cue::World &a_world, cue::SceneInstanceHandle a_scene, cue::EntityHandle a_id)
{
    using namespace cue;
    auto empty = CameraScreen::from_main_camera(a_world, 1);
    if (!empty.has_value() || empty.try_value()->world_to_screen_point({}).isValid ||
        empty.try_value()->screen_point_to_ray({}).isValid || !a_world.set_main_camera(a_id).has_value() ||
        CameraScreen::from_main_camera(a_world, 0).has_value())
    {
        return false;
    }
    auto created = CameraScreen::from_main_camera(a_world, 1);
    if (!created.has_value())
    {
        return false;
    }
    const auto screen = created.take_value();
    const auto behind = screen.world_to_screen_point({0, 0, 4});
    const auto outside = screen.world_to_screen_point({10, 0, 0});
    const auto nearPoint = screen.world_to_screen_point({0, 0, 2.95f});
    const auto farPoint = screen.world_to_screen_point({0, 0, -1000});
    if (behind.isValid || behind.depth != -1 || screen.world_to_screen_point({0, 0, 3}).isValid || !outside.isValid ||
        outside.isInFrustum || outside.position.x <= 1 || !nearPoint.isValid || nearPoint.isInFrustum ||
        !farPoint.isValid || farPoint.isInFrustum ||
        screen.screen_point_to_ray({0, std::numeric_limits<float>::infinity()}).isValid ||
        screen.world_to_screen_point({std::numeric_limits<float>::quiet_NaN(), 0, 0}).isValid)
    {
        return false;
    }
    float screenError = 0;
    float rayError = 0;
    if (!check_projection(a_world, a_id, 1, screenError, rayError))
    {
        return false;
    }

    auto parent = a_world.create_entity(a_scene, "rig", "Rig");
    if (!parent.has_value() || !a_world.set_parent(a_id, *parent.try_value()).has_value())
    {
        return false;
    }
    auto rig = a_world.add_component<TransformComponent>(*parent.try_value());
    auto rotation = math::rotation_euler_xyz(math::float3{0.2f, 0.65f, -0.1f});
    if (!rig.has_value() || !rotation.has_value() ||
        !rig.take_value()->set_local({{0, 20, -487}, rotation.take_value(), {2, 1, 3}}).has_value())
    {
        return false;
    }
    auto pending = CameraScreen::from_main_camera(a_world, 1);
    if (!pending.has_value() || !a_world.refresh_world_transforms().has_value())
    {
        return false;
    }
    const auto before = pending.take_value().screen_point_to_ray({0.5f, 0.5f});
    auto synced = a_world.get_component<const TransformComponent>(a_id);
    if (!synced.has_value() || !before.isValid || before.origin != synced.take_value()->world_pose().position)
    {
        return false;
    }
    for (const auto rect : {fit_display(1920, 1080, 0, 0), fit_display(1920, 1080, 4, 3), fit_display(1281, 719, 9, 16),
                            fit_display(1365, 767, 0, 0)})
    {
        if (!check_projection(a_world, a_id, static_cast<float>(rect.width) / rect.height, screenError, rayError))
        {
            return false;
        }
    }
    std::printf("35 samples: max screen error %.9g, max point-to-ray distance %.9g at 100 units\n", screenError,
                rayError);
    auto camera = a_world.get_component<CameraComponent>(a_id);
    if (!camera.has_value())
    {
        return false;
    }
    camera.take_value()->set_active(false);
    auto disabled = CameraScreen::from_main_camera(a_world, 1);
    return screenError < 5e-6f && rayError < 1e-4f && disabled.has_value() &&
           !disabled.try_value()->screen_point_to_ray({0.5f, 0.5f}).isValid;
}
} // namespace

/// @brief Camera / Mesh の設定検証、World 上の所有と Query、Transform との分離を確認する
int main()
{
    if (!check_rail())
    {
        return 11;
    }
    auto created = cue::World::create();
    if (!created.has_value())
        return 1;
    auto world = created.take_value();
    auto instance = world->create_scene_instance("CameraTest");
    if (!instance.has_value())
        return 2;
    auto entity = world->create_entity(*instance.try_value(), "camera", "Camera");
    if (!entity.has_value())
        return 3;
    auto transform = world->add_component<cue::TransformComponent>(*entity.try_value());
    auto camera = world->add_component<cue::CameraComponent>(*entity.try_value());
    auto mesh = world->add_component<cue::MeshRendererComponent>(*entity.try_value());
    if (!transform.has_value() || !camera.has_value() || !mesh.has_value())
        return 4;
    const auto original = (*camera.try_value())->projection();
    auto invalid = original;
    invalid.nearClip = invalid.farClip;
    if ((*camera.try_value())->set_projection(invalid).has_value() ||
        (*camera.try_value())->projection().nearClip != original.nearClip ||
        (*camera.try_value())->projection_matrix(0).has_value() ||
        !(*camera.try_value())->projection_matrix(16.0f / 9.0f).has_value())
        return 5;
    if ((*mesh.try_value())->set_mesh_id("cue://engine/mesh/unknown").has_value() ||
        (*mesh.try_value())->mesh_id() != cue::k_cubeMeshId ||
        !(*mesh.try_value())->set_mesh_id(cue::k_cubeMeshId).has_value())
        return 6;
    auto local = (*transform.try_value())->local();
    local.position.z = 3;
    if (!(*transform.try_value())->set_local(local).has_value() || !world->initialize().has_value())
        return 7;
    unsigned count = 0;
    auto query = world->for_each<cue::TransformComponent, cue::CameraComponent>(
        [&count](cue::EntityHandle, cue::TransformComponent &a_transform, cue::CameraComponent &a_camera)
        {
            ++count;
            auto view = cue::math::view_from_transform(a_transform.local());
            auto projection = a_camera.projection_matrix(1.0f);
            return view.has_value() && projection.has_value()
                       ? cue::Result<void>::success()
                       : cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "CameraTests.query"});
        });
    if (!query.has_value() || count != 1)
        return 8;
    if (!check_camera_screen(*world, *instance.try_value(), *entity.try_value()))
    {
        return 10;
    }
    return world->shutdown().has_value() ? 0 : 9;
}

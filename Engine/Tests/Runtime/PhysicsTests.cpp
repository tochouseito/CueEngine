#include <chrono>
#include <cstdio>
#include <span>
#include <vector>

#include <Physics/PhysicsSystem.h>
#include <Runtime/CollisionEvent.h>
#include <Runtime/Components/PhysicsComponents.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

namespace
{
constexpr auto k_tick = std::chrono::nanoseconds{16666667};

#define CUE_PHYSICS_CHECK(...)                                                                                         \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Physics test failed at line %d: %s\n", __LINE__, #__VA_ARGS__);                        \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief Entity に初期配置と Collider を設定する。RigidBody が不要な形状は Static として登録する
[[nodiscard]] cue::Result<cue::EntityHandle> place(cue::World &a_world, cue::SceneInstanceHandle a_scene,
                                                   const char *a_id, cue::math::float3 a_position,
                                                   bool a_isTrigger = false)
{
    auto created = a_world.create_entity(a_scene, a_id, a_id);
    if (!created.has_value())
    {
        return created;
    }
    const auto entity = *created.try_value();
    auto transform = a_world.add_component<cue::TransformComponent>(entity);
    if (!transform.has_value())
    {
        return cue::Result<cue::EntityHandle>::failure(*transform.try_error());
    }
    auto local = (*transform.try_value())->local();
    local.position = a_position;
    auto transformed = (*transform.try_value())->set_local(local);
    if (!transformed.has_value())
    {
        return cue::Result<cue::EntityHandle>::failure(*transformed.try_error());
    }
    auto collider = a_world.add_component<cue::ColliderComponent>(entity);
    if (!collider.has_value())
    {
        return cue::Result<cue::EntityHandle>::failure(*collider.try_error());
    }
    (*collider.try_value())->isTrigger = a_isTrigger;
    return created;
}

/// @brief ペアの並び順にかかわらず、同じ Tick に生成された通知数を返す
[[nodiscard]] int count(std::span<const cue::CollisionEvent> a_events, cue::EntityHandle a_first,
                        cue::EntityHandle a_second, cue::CollisionPhase a_phase, bool a_isTrigger)
{
    int matching = 0;
    for (const auto &event : a_events)
    {
        const bool matchesPair = (event.first == a_first && event.second == a_second) ||
                                 (event.first == a_second && event.second == a_first);
        if (matchesPair && event.phase == a_phase && event.isTrigger == a_isTrigger)
        {
            ++matching;
        }
    }
    return matching;
}

/// @brief Dungeon と同じ薄い Box へ斜めに進み、壁の手前で高さを保って滑ることを確認する
int verify_diagonal_wall(cue::World &a_world, cue::SceneInstanceHandle a_scene)
{
    constexpr float k_startX = 0.03535534f;
    constexpr float k_startZ = -4.65f;
    constexpr float k_height = 0.625f;
    constexpr float k_diagonalStep = 0.03535534f;
    const auto player = place(a_world, a_scene, "diagonal-player", {k_startX, k_height, k_startZ});
    const auto wall = place(a_world, a_scene, "north-wall", {0.0f, 0.9f, -6.0f});
    CUE_PHYSICS_CHECK(player.has_value() && wall.has_value());
    const auto playerEntity = *player.try_value();
    auto playerCollider = a_world.get_component<cue::ColliderComponent>(playerEntity);
    auto wallCollider = a_world.get_component<cue::ColliderComponent>(*wall.try_value());
    auto rigidBody = a_world.add_component<cue::RigidBodyComponent>(playerEntity);
    auto playerTransform = a_world.get_component<cue::TransformComponent>(playerEntity);
    CUE_PHYSICS_CHECK(playerCollider.has_value() && wallCollider.has_value() && rigidBody.has_value() &&
                      playerTransform.has_value());
    (*playerCollider.try_value())->halfExtents = {0.4f, k_height, 0.4f};
    (*wallCollider.try_value())->halfExtents = {6.2f, 0.9f, 0.2f};
    (*rigidBody.try_value())->motion = cue::RigidBodyMotion::Kinematic;
    auto &transform = **playerTransform.try_value();
    CUE_PHYSICS_CHECK(a_world.update(k_tick).has_value());

    for (int tick = 0; tick < 60; ++tick)
    {
        auto target = transform.local();
        target.position.x += k_diagonalStep;
        target.position.z -= k_diagonalStep;
        CUE_PHYSICS_CHECK(transform.set_local(target).has_value());
        CUE_PHYSICS_CHECK(a_world.update(k_tick).has_value());
        const auto position = transform.local().position;
        CUE_PHYSICS_CHECK(position.z >= -5.401f && position.y >= k_height - 0.001f &&
                          position.y <= k_height + 0.001f);
    }
    const auto stopped = transform.local().position;
    CUE_PHYSICS_CHECK(stopped.z < -5.39f && stopped.x > 2.0f);
    return 0;
}

/// @brief Mesh の実三角形、Trigger Filter、剛体の力と平面拘束を公開窓口から確認する
int verify_queries_and_shapes()
{
    auto created = cue::World::create();
    CUE_PHYSICS_CHECK(created.has_value());
    auto world = created.take_value();
    auto scene = world->create_scene_instance("physics-query");
    CUE_PHYSICS_CHECK(scene.has_value());
    const auto instance = *scene.try_value();
    const auto mesh = place(*world, instance, "mesh", {0, 0, 0});
    const auto trigger = place(*world, instance, "sensor", {0, 2, 0}, true);
    const auto planar = place(*world, instance, "planar", {15, 0, 4});
    CUE_PHYSICS_CHECK(mesh.has_value() && trigger.has_value() && planar.has_value());
    const auto meshEntity = *mesh.try_value();
    const auto planarEntity = *planar.try_value();
    auto meshCollider = world->get_component<cue::ColliderComponent>(meshEntity);
    auto renderer = world->add_component<cue::MeshRendererComponent>(meshEntity);
    auto planarCollider = world->get_component<cue::ColliderComponent>(planarEntity);
    auto planarBody = world->add_component<cue::RigidBodyComponent>(planarEntity);
    CUE_PHYSICS_CHECK(meshCollider.has_value() && renderer.has_value() && planarCollider.has_value() &&
                      planarBody.has_value());
    (*meshCollider.try_value())->shape = cue::ColliderShape::Mesh;
    (*meshCollider.try_value())->layer = 31;
    (*planarCollider.try_value())->shape = cue::ColliderShape::Box2D;
    (*planarBody.try_value())->useGravity = false;
    // 無効な容量は World 公開前に拒否し、物理専用 Worker がない場合も同じ問い合わせを使える
    cue::PhysicsSettings settings;
    settings.maxBodies = 0;
    CUE_PHYSICS_CHECK(!cue::create_physics_system({}, nullptr, settings).has_value());
    settings = {};
    settings.maxWorkers = 0;
    auto physics = cue::create_physics_system({}, nullptr, settings);
    CUE_PHYSICS_CHECK(physics.has_value());
    auto *simulation = physics.try_value()->get();
    CUE_PHYSICS_CHECK(world->add_system(physics.take_value()).has_value() && world->initialize().has_value());

    cue::PhysicsRay ray{{0, 4, 0}, {0, -2, 0}, 10};
    const auto solidHit = simulation->raycast(*world, ray);
    CUE_PHYSICS_CHECK(solidHit.has_value() && solidHit.try_value()->has_value());
    const auto &hit = **solidHit.try_value();
    CUE_PHYSICS_CHECK(hit.entity == meshEntity && hit.distance > 3.49f && hit.distance < 3.51f &&
                      hit.normal.y > 0.99f);
    ray.includesTriggers = true;
    const auto triggerHit = simulation->raycast(*world, ray);
    CUE_PHYSICS_CHECK(triggerHit.has_value() && triggerHit.try_value()->has_value() &&
                      (**triggerHit.try_value()).entity == *trigger.try_value());
    ray.ignored = *trigger.try_value();
    const auto ignoredRay = simulation->raycast(*world, ray);
    CUE_PHYSICS_CHECK(ignoredRay.has_value() && ignoredRay.try_value()->has_value() &&
                      (**ignoredRay.try_value()).entity == meshEntity);
    cue::PhysicsShapeCast sweep{ray, 0.2f, 0.0f};
    sweep.path.ignored = {};
    sweep.path.layers = std::uint32_t{1} << 31;
    const auto sphere = simulation->cast_shape(*world, sweep);
    CUE_PHYSICS_CHECK(sphere.has_value() && sphere.try_value()->has_value());
    CUE_PHYSICS_CHECK((**sphere.try_value()).entity == meshEntity && (**sphere.try_value()).normal.y > 0.99f &&
                      (**sphere.try_value()).distance > 3.29f && (**sphere.try_value()).distance < 3.31f &&
                      (**sphere.try_value()).position.y > 0.49f && (**sphere.try_value()).position.y < 0.51f);
    sweep.halfHeight = 0.3f;
    const auto capsule = simulation->cast_shape(*world, sweep);
    CUE_PHYSICS_CHECK(capsule.has_value() && capsule.try_value()->has_value() &&
                      (**capsule.try_value()).distance > 2.99f && (**capsule.try_value()).distance < 3.01f);
    sweep.path.layers = 0;
    const auto empty = simulation->cast_shape(*world, sweep);
    CUE_PHYSICS_CHECK(empty.has_value() && !empty.try_value()->has_value());
    sweep.radius = -1.0f;
    CUE_PHYSICS_CHECK(!simulation->cast_shape(*world, sweep).has_value());

    cue::PhysicsBoxOverlap box{{0, 0.5f, 0}, {0.8f, 2.5f, 0.8f}};
    const auto solids = simulation->overlap_box(*world, box);
    CUE_PHYSICS_CHECK(solids.has_value() && solids.try_value()->size() == 1 && solids.try_value()->front() == meshEntity);
    box.includesTriggers = true;
    const auto all = simulation->overlap_box(*world, box);
    CUE_PHYSICS_CHECK(all.has_value() && all.try_value()->size() == 2);
    box.ignored = *trigger.try_value();
    box.layers = 1;
    const auto filtered = simulation->overlap_box(*world, box);
    CUE_PHYSICS_CHECK(filtered.has_value() && filtered.try_value()->empty());
    box.halfExtents.x = 0.0f;
    CUE_PHYSICS_CHECK(!simulation->overlap_box(*world, box).has_value());

    ray.direction = {};
    CUE_PHYSICS_CHECK(!simulation->raycast(*world, ray).has_value());

    CUE_PHYSICS_CHECK(!simulation->add_force(*world, meshEntity, {10, 0, 0}).has_value());
    CUE_PHYSICS_CHECK(simulation->add_impulse(*world, planarEntity, {2, 0, 10}).has_value());
    CUE_PHYSICS_CHECK(world->update(k_tick).has_value());
    const auto pose = world->get_component<const cue::TransformComponent>(planarEntity);
    CUE_PHYSICS_CHECK(pose.has_value());
    const auto impulsePosition = (*pose.try_value())->local().position;
    CUE_PHYSICS_CHECK(impulsePosition.x > 15.01f && impulsePosition.z == 4.0f);
    CUE_PHYSICS_CHECK(simulation->add_force(*world, planarEntity, {120, 0, 0}).has_value());
    CUE_PHYSICS_CHECK(world->update(k_tick).has_value());
    const auto forcePosition = (*pose.try_value())->local().position;
    CUE_PHYSICS_CHECK(forcePosition.x - impulsePosition.x > impulsePosition.x - 15.0f && forcePosition.z == 4.0f);
    CUE_PHYSICS_CHECK(world->shutdown().has_value());
    return 0;
}

/// @brief 物理反応・固定 Tick の通知・Sensor を通過する運動を本物の Jolt World で確認する
int run()
{
    using cue::CollisionPhase;
    std::vector<cue::CollisionEvent> events;
    float enterPosition = 0.0f;
    auto created = cue::World::create();
    CUE_PHYSICS_CHECK(created.has_value());
    auto world = created.take_value();
    auto scene = world->create_scene_instance("physics");
    CUE_PHYSICS_CHECK(scene.has_value());
    const auto instance = *scene.try_value();

    auto floor = place(*world, instance, "floor", {0.0f, -0.5f, 0.0f});
    auto drop = place(*world, instance, "drop", {0.0f, 2.0f, 0.0f});
    auto player = place(*world, instance, "player", {0.0f, 0.0f, 5.0f});
    auto trigger = place(*world, instance, "trigger", {2.0f, 0.0f, 5.0f}, true);
    auto wall = place(*world, instance, "wall", {4.0f, 0.0f, 5.0f});
    CUE_PHYSICS_CHECK(floor.has_value() && drop.has_value() && player.has_value() && trigger.has_value() &&
                      wall.has_value());
    auto rigidDrop = world->add_component<cue::RigidBodyComponent>(*drop.try_value());
    auto rigidPlayer = world->add_component<cue::RigidBodyComponent>(*player.try_value());
    CUE_PHYSICS_CHECK(rigidDrop.has_value() && rigidPlayer.has_value());
    (*rigidPlayer.try_value())->motion = cue::RigidBodyMotion::Kinematic;
    const auto playerEntity = *player.try_value();
    const auto triggerEntity = *trigger.try_value();
    auto physics = cue::create_physics_system([&](cue::World &a_world, std::span<const cue::CollisionEvent> a_batch)
                                              {
                                                  events.assign(a_batch.begin(), a_batch.end());
                                                  if (count(a_batch, playerEntity, triggerEntity,
                                                            CollisionPhase::Enter, true) == 1)
                                                  {
                                                      auto pose = a_world.get_component<const cue::TransformComponent>(
                                                          playerEntity);
                                                      if (!pose.has_value())
                                                      {
                                                          return cue::Result<void>::failure(*pose.try_error());
                                                      }
                                                      enterPosition = (*pose.try_value())->world_pose().position.x;
                                                  }
                                                  return cue::Result<void>::success();
                                              });
    CUE_PHYSICS_CHECK(physics.has_value());
    CUE_PHYSICS_CHECK(world->add_system(physics.take_value()).has_value());
    CUE_PHYSICS_CHECK(world->initialize().has_value());

    int floorEnter = 0;
    int floorStay = 0;
    for (int tick = 0; tick < 120; ++tick)
    {
        events.clear();
        CUE_PHYSICS_CHECK(world->update(k_tick).has_value());
        floorEnter += count(events, *floor.try_value(), *drop.try_value(), CollisionPhase::Enter, false);
        floorStay += count(events, *floor.try_value(), *drop.try_value(), CollisionPhase::Stay, false);
    }
    auto solved = world->get_component<const cue::TransformComponent>(*drop.try_value());
    CUE_PHYSICS_CHECK(solved.has_value());
    const auto height = (*solved.try_value())->local().position.y;
    CUE_PHYSICS_CHECK(height > 0.45f && height < 0.55f && floorEnter == 1 && floorStay > 0);

    // Script と同じ Local Transform の書き込み経路で Kinematic の移動を要求する
    auto moved = world->get_component<cue::TransformComponent>(*player.try_value());
    CUE_PHYSICS_CHECK(moved.has_value());
    auto &transform = **moved.try_value();
    auto local = transform.local();
    local.position.x = 2.0f;
    CUE_PHYSICS_CHECK(transform.set_local(local).has_value());
    events.clear();
    CUE_PHYSICS_CHECK(world->update(k_tick).has_value());
    CUE_PHYSICS_CHECK(transform.local().position.x > 1.9f);
    CUE_PHYSICS_CHECK(count(events, *player.try_value(), *trigger.try_value(), CollisionPhase::Enter, true) == 1);
    CUE_PHYSICS_CHECK(enterPosition > 1.9f);
    CUE_PHYSICS_CHECK(count(events, *player.try_value(), *trigger.try_value(), CollisionPhase::Stay, true) == 0);
    events.clear();
    CUE_PHYSICS_CHECK(world->update(k_tick).has_value());
    CUE_PHYSICS_CHECK(count(events, *player.try_value(), *trigger.try_value(), CollisionPhase::Stay, true) == 1);

    local.position.x = 6.0f;
    CUE_PHYSICS_CHECK(transform.set_local(local).has_value());
    events.clear();
    CUE_PHYSICS_CHECK(world->update(k_tick).has_value());
    CUE_PHYSICS_CHECK(transform.local().position.x > 2.9f && transform.local().position.x < 3.1f);
    CUE_PHYSICS_CHECK(count(events, *player.try_value(), *wall.try_value(), CollisionPhase::Enter, false) == 1);
    local.position.x = 0.0f;
    CUE_PHYSICS_CHECK(transform.set_local(local).has_value());
    events.clear();
    CUE_PHYSICS_CHECK(world->update(k_tick).has_value());
    CUE_PHYSICS_CHECK(count(events, *player.try_value(), *trigger.try_value(), CollisionPhase::Exit, true) == 1);
    const int diagonalResult = verify_diagonal_wall(*world, instance);
    if (diagonalResult != 0)
    {
        return diagonalResult;
    }
    CUE_PHYSICS_CHECK(world->shutdown().has_value());
    return 0;
}
} // namespace

/// @brief テスト失敗時は検出した行番号を CTest に返す
int main()
{
    const int existing = run();
    return existing != 0 ? existing : verify_queries_and_shapes();
}

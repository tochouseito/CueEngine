#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <Physics/PhysicsSystem.h>
#include <Runtime/CollisionEvent.h>
#include <Runtime/Components/PhysicsComponents.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Prefab.h>
#include <Scene/Scene.h>
#include <SceneRuntime/PrefabInstantiation.h>
#include <SceneRuntime/SceneInstantiation.h>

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

/// @brief Script の start または update と同じ順序で、壁の向こうへ 1 回だけ移動を要求する
struct FirstMove final : cue::WorldSystem
{
    cue::SceneInstanceHandle instance;
    cue::EntityHandle actor;
    std::uint64_t moveTick = 1;
    bool changesScale = false;

    /// @brief 初期化の完了時に World 行列が再同期される前に移動する
    cue::Result<void> initialize(cue::World &a_world) override
    {
        return moveTick == 0 ? move(a_world) : cue::Result<void>::success();
    }

    /// @brief 物理更新の手前で Local の目標位置を変更する
    cue::Result<void> update(cue::World &a_world, const cue::WorldUpdateContext &a_context) override
    {
        return moveTick == a_context.tick ? move(a_world) : cue::Result<void>::success();
    }

    /// @brief 半幅 0.5 の Box が X=2 の壁をまたぐ距離を指定する
    cue::Result<void> move(cue::World &a_world)
    {
        const auto found = a_world.find_by_name(instance, "Actor");
        if (!found.has_value())
        {
            return cue::Result<void>::failure(*found.try_error());
        }
        actor = *found.try_value();
        auto transform = a_world.get_component<cue::TransformComponent>(actor);
        if (!transform.has_value())
        {
            return cue::Result<void>::failure(*transform.try_error());
        }
        auto target = (*transform.try_value())->local();
        target.position.x = 4.0f;
        if (changesScale)
        {
            target.scale.y = 1.5f;
        }
        return (*transform.try_value())->set_local(target);
    }
};

enum class MoveCase
{
    Start,
    FirstTick,
    SecondTick,
    QueryBeforeMove,
    QueryAfterStart,
    AddedScene,
    DeferredPrefab,
    Resized
};

/// @brief 問い合わせや追加時期に関係なく、初回 Sweep が同じ位置で止まり Enter を 1 回だけ通知する
int verify_first_move(MoveCase a_case)
{
    auto created = cue::World::create();
    CUE_PHYSICS_CHECK(created.has_value());
    auto world = created.take_value();
    const auto scene = world->create_scene_instance("lane");
    CUE_PHYSICS_CHECK(scene.has_value());
    const auto wall = place(*world, *scene.try_value(), "wall", {2, 0, 5});
    CUE_PHYSICS_CHECK(wall.has_value());
    auto movement = std::make_unique<FirstMove>();
    auto *driver = movement.get();
    const bool startsEarly = a_case == MoveCase::Start || a_case == MoveCase::QueryAfterStart;
    const bool isAdded = a_case == MoveCase::AddedScene || a_case == MoveCase::DeferredPrefab;
    const bool startsLate = isAdded || a_case == MoveCase::SecondTick || a_case == MoveCase::Resized;
    driver->moveTick = startsEarly ? 0 : startsLate ? 2 : 1;
    driver->changesScale = a_case == MoveCase::Resized;
    int enters = 0;
    auto physics = cue::create_physics_system([&](cue::World &, std::span<const cue::CollisionEvent> a_events)
    {
        enters += count(a_events, driver->actor, *wall.try_value(), cue::CollisionPhase::Enter, false);
        return cue::Result<void>::success();
    });
    CUE_PHYSICS_CHECK(physics.has_value());
    auto *simulation = physics.try_value()->get();
    CUE_PHYSICS_CHECK(world->add_system(std::move(movement)).has_value());
    CUE_PHYSICS_CHECK(world->add_system(physics.take_value()).has_value());
    if (isAdded)
    {
        CUE_PHYSICS_CHECK(world->initialize().has_value() && world->update(k_tick).has_value());
    }

    cue::SceneDescriptor definition;
    definition.sceneId = "10000000-0000-4000-8000-000000000001";
    definition.name = "First movement";
    auto &actor = definition.objects.emplace_back();
    actor.objectId = "10000000-0000-4000-8000-000000000002";
    actor.name = "Actor";
    // 原点や Transform だけで Sweep を始めると壁と異なる通路に入る
    actor.transform->position.z = 2;
    actor.collider.emplace().offset.z = 3;
    actor.rigidBody.emplace().motion = cue::SceneRigidBodyMotion::Kinematic;
    if (a_case == MoveCase::DeferredPrefab)
    {
        const auto prefab = cue::Prefab::create(std::move(definition));
        CUE_PHYSICS_CHECK(prefab.has_value());
        auto queued = cue::defer_prefab(*prefab.try_value(), *world, {}, [driver](cue::SceneInstanceHandle a_instance)
        {
            driver->instance = a_instance;
        });
        CUE_PHYSICS_CHECK(queued.has_value() && driver->instance.world == 0);
    }
    else
    {
        const auto actorScene = cue::Scene::create(std::move(definition));
        CUE_PHYSICS_CHECK(actorScene.has_value());
        const auto added = cue::instantiate_scene(*actorScene.try_value(), *world);
        CUE_PHYSICS_CHECK(added.has_value());
        driver->instance = *added.try_value();
    }
    if (!isAdded)
    {
        CUE_PHYSICS_CHECK(world->initialize().has_value());
    }
    if (a_case == MoveCase::QueryBeforeMove || a_case == MoveCase::QueryAfterStart)
    {
        const auto hit = simulation->raycast(*world, {{0, 2, 5}, {0, -1, 0}, 4});
        const auto expected = world->find_by_name(driver->instance, "Actor");
        CUE_PHYSICS_CHECK(expected.has_value() && hit.has_value() && hit.try_value()->has_value() &&
                          (**hit.try_value()).entity == *expected.try_value());
    }
    if (a_case == MoveCase::SecondTick || a_case == MoveCase::Resized)
    {
        CUE_PHYSICS_CHECK(world->update(k_tick).has_value());
    }
    CUE_PHYSICS_CHECK(world->update(k_tick).has_value() && enters == 1);
    CUE_PHYSICS_CHECK(world->update(k_tick).has_value() && enters == 1);
    const auto pose = world->get_component<const cue::TransformComponent>(driver->actor);
    CUE_PHYSICS_CHECK(pose.has_value());
    const auto position = (*pose.try_value())->world_pose().position;
    CUE_PHYSICS_CHECK(position.x > 0.998f && position.x < 1.001f && position.z > 1.999f && position.z < 2.001f);
    CUE_PHYSICS_CHECK(world->shutdown().has_value());
    return 0;
}

/// @brief Scene を通さない実行時の親 Scale 変更も、既存 Shape の再利用前に検査する
int verify_runtime_dimensions()
{
    using namespace cue;
    auto created = World::create();
    CUE_PHYSICS_CHECK(created.has_value());
    auto world = created.take_value();
    const auto scene = world->create_scene_instance("dimensions");
    CUE_PHYSICS_CHECK(scene.has_value());
    const auto parent = world->create_entity(*scene.try_value(), "parent", "Parent");
    const auto child = place(*world, *scene.try_value(), "small-sphere", {});
    CUE_PHYSICS_CHECK(parent.has_value() && child.has_value());
    const auto transform = world->add_component<TransformComponent>(*parent.try_value());
    const auto shape = world->get_component<ColliderComponent>(*child.try_value());
    CUE_PHYSICS_CHECK(transform.has_value() && shape.has_value());
    (*shape.try_value())->shape = ColliderShape::Sphere;
    (*shape.try_value())->radius = 0.00005f;
    math::floatTransform local;
    local.scale.x = -2.0f;
    CUE_PHYSICS_CHECK((*transform.try_value())->set_local(local).has_value());
    CUE_PHYSICS_CHECK(world->set_parent(*child.try_value(), *parent.try_value()).has_value());
    auto physics = create_physics_system();
    CUE_PHYSICS_CHECK(physics.has_value() && world->add_system(physics.take_value()).has_value());
    CUE_PHYSICS_CHECK(world->initialize().has_value() && world->update(k_tick).has_value());

    const auto updated = world->get_component<TransformComponent>(*parent.try_value());
    local.scale.x = std::nextafter(-2.0f, 0.0f);
    CUE_PHYSICS_CHECK(updated.has_value() && (*updated.try_value())->set_local(local).has_value());
    const auto result = world->update(k_tick);
    CUE_PHYSICS_CHECK(!result.has_value() && result.try_error()->operation.starts_with("Physics.collider.radius") &&
                      result.try_error()->operation.find("small-sphere") != std::string::npos);
    return 0;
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

/// @brief 1 Tick で二つの Sensor を横断し、次の Tick、マスク、無効化、壁の裏に誤通知しない
int verify_crossings()
{
    auto created = cue::World::create();
    CUE_PHYSICS_CHECK(created.has_value());
    auto world = created.take_value();
    auto scene = world->create_scene_instance("sweep");
    CUE_PHYSICS_CHECK(scene.has_value());
    const auto instance = *scene.try_value();
    auto mover = place(*world, instance, "moving", {0, 0, 0});
    auto farGate = place(*world, instance, "second", {6,0,0}, true);
    auto nearGate = place(*world, instance, "first", {2,0,0}, true);
    auto legacy = place(*world, instance, "legacy", {4,0,0}, true);
    auto wall = place(*world, instance, "block", {12,0,0});
    auto hidden = place(*world, instance, "behind", {14,0,0}, true);
    CUE_PHYSICS_CHECK(mover.has_value() && farGate.has_value() && nearGate.has_value() && legacy.has_value() && wall.has_value() && hidden.has_value());
    const auto entity = *mover.try_value();
    const auto first = *nearGate.try_value();
    const auto second = *farGate.try_value();
    auto body = world->add_component<cue::RigidBodyComponent>(entity);
    CUE_PHYSICS_CHECK(body.has_value());
    (*body.try_value())->motion = cue::RigidBodyMotion::Kinematic;
    for (auto sensor : {first, second, *hidden.try_value()})
    {
        auto value = world->get_component<cue::ColliderComponent>(sensor);
        CUE_PHYSICS_CHECK(value.has_value());
        (*value.try_value())->continuousTrigger = true;
        (*value.try_value())->triggerLayers = 1u << 9;
    }
    auto layer = world->get_component<cue::ColliderComponent>(entity);
    CUE_PHYSICS_CHECK(layer.has_value());
    (*layer.try_value())->layer = 9;
    std::vector<cue::CollisionEvent> events;
    auto physics = cue::create_physics_system([&](cue::World &, std::span<const cue::CollisionEvent> a_batch)
    {
        for (auto event : a_batch)
        {
            if (event.isTrigger) { events.push_back(event); }
        }
        return cue::Result<void>::success();
    });
    CUE_PHYSICS_CHECK(physics.has_value() && world->add_system(physics.take_value()).has_value());
    CUE_PHYSICS_CHECK(world->initialize().has_value() && world->update(k_tick).has_value());
    const auto move = [&](float a_x)
    {
        events.clear();
        auto transform = world->get_component<cue::TransformComponent>(entity);
        if (!transform.has_value()) { return false; }
        auto local = (*transform.try_value())->local();
        local.position.x = a_x;
        return (*transform.try_value())->set_local(local).has_value() && world->update(k_tick).has_value();
    };
    using cue::CollisionPhase;
    CUE_PHYSICS_CHECK(move(18) && events.size() == 4);
    const std::span<const cue::CollisionEvent> pairs(events);
    CUE_PHYSICS_CHECK(count(pairs.first(1), entity, first, CollisionPhase::Enter, true) == 1);
    CUE_PHYSICS_CHECK(count(pairs.subspan(1,1), entity, first, CollisionPhase::Exit, true) == 1);
    CUE_PHYSICS_CHECK(count(pairs.subspan(2,1), entity, second, CollisionPhase::Enter, true) == 1);
    CUE_PHYSICS_CHECK(count(pairs.last(1), entity, second, CollisionPhase::Exit, true) == 1);
    CUE_PHYSICS_CHECK(move(10) && events.empty());
    CUE_PHYSICS_CHECK(world->set_active(second, false).has_value());
    CUE_PHYSICS_CHECK(move(0) && events.size() == 2);
    auto masked = world->get_component<cue::ColliderComponent>(entity);
    CUE_PHYSICS_CHECK(masked.has_value());
    (*masked.try_value())->layer = 8;
    CUE_PHYSICS_CHECK(move(10) && events.empty());
    (*masked.try_value())->layer = 9;
    CUE_PHYSICS_CHECK(move(2) && count(events,entity,first,CollisionPhase::Enter,true) == 1 &&
                      count(events,entity,first,CollisionPhase::Exit,true) == 0);
    CUE_PHYSICS_CHECK(move(2) && count(events,entity,first,CollisionPhase::Stay,true) == 1);
    CUE_PHYSICS_CHECK(move(0) && count(events,entity,first,CollisionPhase::Exit,true) == 1);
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
/// @brief 衝突中に返却した弾を同じ Trigger 内に再貸出し、速度・力積・前回の通知を分離する
int verify_pooled_projectile()
{
    using namespace cue;
    auto created = World::create();
    CUE_PHYSICS_CHECK(created.has_value());
    auto world = created.take_value();
    auto scene = world->create_scene_instance("sensor");
    CUE_PHYSICS_CHECK(scene.has_value());
    auto trigger = place(*world, *scene.try_value(), "sensor", {}, true);
    CUE_PHYSICS_CHECK(trigger.has_value());
    SceneDescriptor descriptor;
    descriptor.name = "Projectile";
    descriptor.sceneId = "c0329000-0000-4000-8000-000000000010";
    auto &bullet = descriptor.objects.emplace_back();
    constexpr auto k_bullet = "c0329000-0000-4000-8000-000000000011";
    bullet.name = "Bullet";
    bullet.objectId = k_bullet;
    bullet.collider.emplace().shape = SceneColliderShape::Sphere;
    bullet.rigidBody.emplace().useGravity = false;
    auto prefab = Prefab::create(std::move(descriptor));
    CUE_PHYSICS_CHECK(prefab.has_value());
    auto made = create_prefab_pool(*prefab.try_value(), *world, {1, 0, 1});
    CUE_PHYSICS_CHECK(made.has_value());
    auto pool = made.take_value();
    auto first = pool->acquire();
    CUE_PHYSICS_CHECK(first.has_value());
    const auto lease = first.take_value();
    auto before = world->find_by_id(lease.instance, k_bullet);
    CUE_PHYSICS_CHECK(before.has_value());
    const auto prior = before.take_value();
    std::vector<CollisionEvent> events;
    PhysicsSimulation *simulation = nullptr;
    bool returned = false;
    auto physics = create_physics_system([&](World &a_world, std::span<const CollisionEvent> a_events)
    {
        events.assign(a_events.begin(), a_events.end());
        if (!returned && count(events, prior, *trigger.try_value(), CollisionPhase::Enter, true) == 1)
        {
            auto queued = simulation->add_impulse(a_world, prior, {20, 0, 0});
            if (!queued.has_value())
            {
                return queued;
            }
            returned = pool->release(lease).has_value() && !pool->release(lease).has_value() &&
                       !pool->collect_returns().has_value() && !pool->resolve(lease).has_value();
        }
        return Result<void>::success();
    });
    CUE_PHYSICS_CHECK(physics.has_value());
    simulation = physics.try_value()->get();
    CUE_PHYSICS_CHECK(world->add_system(physics.take_value()).has_value() && world->initialize().has_value());
    CUE_PHYSICS_CHECK(simulation->add_impulse(*world, prior, {3, 0, 0}).has_value());
    CUE_PHYSICS_CHECK(world->update(k_tick).has_value() && returned);
    CUE_PHYSICS_CHECK(!simulation->add_impulse(*world, prior, {1, 0, 0}).has_value());
    CUE_PHYSICS_CHECK(pool->collect_returns().has_value());
    auto second = pool->acquire();
    CUE_PHYSICS_CHECK(second.has_value());
    auto next = world->find_by_id(second.try_value()->instance, k_bullet);
    CUE_PHYSICS_CHECK(next.has_value() && next.try_value()->index == prior.index && *next.try_value() != prior);
    for (const auto phase : {CollisionPhase::Enter, CollisionPhase::Stay})
    {
        events.clear();
        CUE_PHYSICS_CHECK(world->update(k_tick).has_value());
        CUE_PHYSICS_CHECK(events.size() == 1 && count(events, *next.try_value(), *trigger.try_value(), phase, true) == 1);
        auto pose = world->current_world_pose(*next.try_value());
        CUE_PHYSICS_CHECK(pose.has_value() && std::abs(pose.try_value()->position.x) < 1.0e-5f);
    }
    auto hits = simulation->overlap_box(*world, {{}, {1, 1, 1}});
    CUE_PHYSICS_CHECK(hits.has_value() && hits.try_value()->size() == 1 && hits.try_value()->front() == *next.try_value());
    return 0;
}
} // namespace

/// @brief テスト失敗時は検出した行番号を CTest に返す
int main()
{
    CUE_PHYSICS_CHECK(verify_pooled_projectile() == 0);
    CUE_PHYSICS_CHECK(verify_first_move(MoveCase::FirstTick) == 0);
    CUE_PHYSICS_CHECK(verify_first_move(MoveCase::SecondTick) == 0);
    CUE_PHYSICS_CHECK(verify_first_move(MoveCase::QueryBeforeMove) == 0);
    CUE_PHYSICS_CHECK(verify_first_move(MoveCase::Start) == 0);
    CUE_PHYSICS_CHECK(verify_first_move(MoveCase::QueryAfterStart) == 0);
    CUE_PHYSICS_CHECK(verify_first_move(MoveCase::AddedScene) == 0);
    CUE_PHYSICS_CHECK(verify_first_move(MoveCase::DeferredPrefab) == 0);
    CUE_PHYSICS_CHECK(verify_first_move(MoveCase::Resized) == 0);
    CUE_PHYSICS_CHECK(verify_crossings() == 0);
    CUE_PHYSICS_CHECK(verify_runtime_dimensions() == 0);
    const int existing = run();
    return existing != 0 ? existing : verify_queries_and_shapes();
}

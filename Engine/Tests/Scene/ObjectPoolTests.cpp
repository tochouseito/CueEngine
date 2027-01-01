#include <Runtime/ObjectPool.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <utility>

#include <Memory/MemoryAllocator.h>
#include <Runtime/CameraRailSystem.h>
#include <Runtime/Components/AudioSourceComponent.h>
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/PointLightComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Prefab.h>
#include <SceneRuntime/PrefabInstantiation.h>
#include <SceneRuntime/RenderSceneExtraction.h>

namespace
{
using namespace cue;
using namespace std::chrono_literals;

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "ObjectPoolTests:%d: %s\n", __LINE__, #__VA_ARGS__);                                  \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

constexpr auto k_root = "c0328000-c000-4000-8000-000000000003";
constexpr auto k_child = "c0328000-c000-4000-8000-000000000004";
constexpr auto k_camera = "c0328000-c000-4000-8000-000000000005";

/// @brief 異なる定義で同じ Object ID を使い、ID だけで別の貸出を参照できないことを試す
Result<Prefab> make_prefab(bool a_withChild)
{
    SceneDescriptor scene;
    scene.sceneId = a_withChild ? "c0328000-c000-4000-8000-000000000001" : "c0328000-c000-4000-8000-000000000002";
    scene.name = a_withChild ? "Target" : "Projectile";
    SceneObjectDescriptor root;
    root.objectId = k_root;
    root.name = scene.name;
    root.transform = math::floatTransform{{1, 0, 0}};
    scene.objects.push_back(root);
    if (a_withChild)
    {
        SceneObjectDescriptor child;
        child.name = "Child";
        child.objectId = k_child;
        child.parentObjectId = k_root;
        child.isActive = false;
        child.transform = math::floatTransform{{2, 0, 0}};
        scene.objects.push_back(child);
    }
    return Prefab::create(std::move(scene));
}

/// @brief 返却待ちを待機枠に数えず、公開 Entity と使用中の個体数を別々に照合する
bool matches(const ObjectPool &a_pool, std::size_t a_available, std::size_t a_used, std::size_t a_pending,
             std::uint64_t a_expansions = 0, std::uint64_t a_exhaustions = 0)
{
    auto stats = a_pool.statistics();
    CHECK(stats.has_value());
    const auto &s = *stats.try_value();
    CHECK(s.capacity == a_available + a_used + a_pending && s.available == a_available && s.inUse == a_used &&
          s.pending == a_pending && s.expansions == a_expansions && s.exhaustions == a_exhaustions);
    return true;
}

/// @brief 非 Active を含む列挙にも、退避している Entity は出ない
bool visible(World &a_world, std::size_t a_count)
{
    auto entities = a_world.entities();
    CHECK(entities.has_value() && entities.try_value()->size() == a_count);
    std::size_t visits = 0;
    auto visited = a_world.for_each_present<TransformComponent>(
        [&](EntityHandle, const TransformComponent &)
        {
            ++visits;
            return Result<void>::success();
        });
    CHECK(visited.has_value() && visits == a_count);
    return true;
}

/// @brief 容量、別プール、返却待ち、古い貸出と生の Handle、通常生成との共存を確認する
bool check_leases(const Prefab &a_target, const Prefab &a_projectile)
{
    auto created = World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    for (const auto settings : {ObjectPoolSettings{1, 1, 0}, ObjectPoolSettings{2, 1, 1}, ObjectPoolSettings{0, 0, 4}})
    {
        CHECK(!create_prefab_pool(a_target, *world, settings).has_value());
    }
    auto targets = create_prefab_pool(a_target, *world, {1, 0, 1});
    auto shots = create_prefab_pool(a_projectile, *world, {1, 2, 4});
    CHECK(targets.has_value() && shots.has_value() && world->initialize().has_value());
    auto first = targets.take_value();
    auto second = shots.take_value();
    CHECK(visible(*world, 0) && matches(*first, 1, 0, 0) && matches(*second, 1, 0, 0));

    auto target = first->acquire();
    auto shot = second->acquire();
    CHECK(target.has_value() && shot.has_value() && visible(*world, 3));
    const auto old = target.take_value();
    const auto other = shot.take_value();
    CHECK(first->resolve(old).has_value() && !second->resolve(old).has_value());
    CHECK(!first->release(other).has_value() && !second->release(old).has_value());
    CHECK(matches(*first, 0, 1, 0) && matches(*second, 0, 1, 0));
    auto root = world->find_by_id(old.instance, k_root);
    auto child = world->find_by_id(old.instance, k_child);
    CHECK(root.has_value() && child.has_value());
    const auto oldRoot = root.take_value();
    const auto oldChild = child.take_value();
    CHECK(!world->create_entity(old.instance, "extra", "extra").has_value());
    CHECK(!world->destroy_entity(oldRoot).has_value() && !world->destroy_scene_instance(old.instance).has_value());
    CHECK(world->set_active(oldChild, true).has_value());

    bool rejected = false;
    std::thread worker(
        [&]
        {
            const auto wrong = first->release(old);
            rejected = !wrong.has_value() && wrong.try_error()->category == ErrorCategory::WrongThread;
        });
    worker.join();
    CHECK(rejected && first->resolve(old).has_value());
    rejected = false;
    // 旧貸出中に記録されたコマンドが、再貸出後に確定しても新しい世代には作用しない
    WorldCommandBuffer commands;
    CHECK(commands.destroy_entity(oldChild).has_value() && world->defer_commands(commands).has_value());
    auto query = world->for_each<const TransformComponent>(
        [&](EntityHandle a_id, const TransformComponent &)
        {
            if (a_id == oldRoot)
            {
                rejected = world->set_parent(oldChild, {}).has_value() && first->release(old).has_value() &&
                           !first->collect_returns().has_value() &&
                           !second->acquire().has_value() &&
                           !world->get_component<TransformComponent>(oldChild).has_value();
            }
            return Result<void>::success();
        });
    CHECK(query.has_value() && rejected);
    CHECK(!first->release(old).has_value() && !first->resolve(old).has_value() && visible(*world, 1));
    auto full = first->acquire();
    CHECK(!full.has_value() && full.try_error()->operation == "ObjectPool.exhausted" && matches(*first, 0, 0, 1, 0, 1));
    CHECK(first->collect_returns().has_value() && first->collect_returns().has_value() &&
          matches(*first, 1, 0, 0, 0, 1));
    auto reused = first->acquire();
    CHECK(reused.has_value());
    const auto next = reused.take_value();
    CHECK(old.slot == next.slot && old.instance.index == next.instance.index && old.instance != next.instance);
    CHECK(!first->release(old).has_value() && !first->resolve(old).has_value() && first->resolve(next).has_value());
    CHECK(!world->find_by_id(old.instance, k_root).has_value() && !world->set_active(oldRoot, false).has_value());
    CHECK(!world->get_component<TransformComponent>(oldChild).has_value() &&
          !world->destroy_entity(oldRoot).has_value());
    auto nextChild = world->find_by_id(next.instance, k_child);
    auto nextRoot = world->find_by_id(next.instance, k_root);
    CHECK(nextChild.has_value() && nextRoot.has_value());
    CHECK(nextChild.try_value()->index == oldChild.index && *nextChild.try_value() != oldChild);
    auto link = world->parent(*nextChild.try_value());
    auto active = world->is_active(*nextChild.try_value());
    CHECK(link.has_value() && *link.try_value() == *nextRoot.try_value() && active.has_value() && !*active.try_value());
    CHECK(world->update(1ms).has_value());
    auto pose = world->current_world_pose(*nextChild.try_value());
    CHECK(pose.has_value() && pose.try_value()->position.x == 3);

    // 最後の増設は上限までの 1 個だけ。別プールの返却待ちと無関係に使える
    CHECK(first->release(next).has_value());
    auto b = second->acquire();
    CHECK(b.has_value() && matches(*second, 1, 2, 0, 1));
    auto c = second->acquire();
    auto d = second->acquire();
    CHECK(c.has_value() && d.has_value() && !second->acquire().has_value() && matches(*second, 0, 4, 0, 2, 1));
    CHECK(visible(*world, 4) && second->release(other).has_value() && second->release(*d.try_value()).has_value());
    CHECK(matches(*second, 0, 2, 2, 2, 1) && second->collect_returns().has_value() && matches(*second, 2, 2, 0, 2, 1));
    auto normal = instantiate_prefab(a_projectile, *world);
    CHECK(normal.has_value() && visible(*world, 3));
    first.reset();
    second.reset();
    CHECK(visible(*world, 1) && world->destroy_scene_instance(*normal.try_value()).has_value() && visible(*world, 0));
    return true;
}

/// @brief 増設の途中で生成が失敗しても、直前の貸出だけが残り再試行できる
bool check_rollback(const Prefab &a_projectile)
{
    auto created = World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    int attempts = 0;
    SceneInstanceHandle beforeLoan;
    EntityHandle beforeLoanRoot;
    SceneInstanceHandle rolledBack;
    auto factory = [&](World &a_owner)
    {
        ++attempts;
        if (attempts == 3)
        {
            return Result<SceneInstanceHandle>::failure({ErrorCategory::PlatformFailure, "Test.factory"});
        }
        auto instance = instantiate_prefab(a_projectile, a_owner);
        if (instance.has_value() && attempts == 1)
        {
            beforeLoan = *instance.try_value();
            auto entity = a_owner.find_by_id(beforeLoan, k_root);
            if (entity.has_value())
            {
                beforeLoanRoot = entity.take_value();
            }
        }
        if (instance.has_value() && attempts == 2)
        {
            rolledBack = *instance.try_value();
        }
        return instance;
    };
    auto initial = ObjectPool::create(*world, {3, 1, 3}, factory);
    CHECK(!initial.has_value() && visible(*world, 0));
    attempts = 0;
    auto result = ObjectPool::create(*world, {1, 2, 3}, factory);
    CHECK(result.has_value());
    auto pool = result.take_value();
    auto active = pool->acquire();
    CHECK(active.has_value());
    CHECK(beforeLoanRoot.world != 0 && beforeLoan.index == active.try_value()->instance.index);
    CHECK(!world->find_by_id(beforeLoan, k_root).has_value() && !world->set_active(beforeLoanRoot, false).has_value());
    auto failed = pool->acquire();
    CHECK(!failed.has_value() && failed.try_error()->operation == "Test.factory" && matches(*pool, 0, 1, 0));
    CHECK(visible(*world, 1) && pool->resolve(*active.try_value()).has_value());
    auto retry = pool->acquire();
    CHECK(retry.has_value() && matches(*pool, 1, 2, 0, 1));
    CHECK(retry.try_value()->instance.index == rolledBack.index && !world->find_by_id(rolledBack, k_root).has_value());
    world.reset();
    CHECK(!pool->acquire().has_value() && !pool->statistics().has_value() &&
          !pool->release(*active.try_value()).has_value());
    return true;
}
/// @brief 生成中に所有 World が停止した場合、すでに破棄された実体を二重に回収しない
bool check_world_stop(const Prefab &a_projectile)
{
    auto created = World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    int attempts = 0;
    auto pool = ObjectPool::create(*world, {2, 0, 2},
                                   [&](World &a_owner)
                                   {
                                       if (++attempts == 2)
                                       {
                                           auto stopped = a_owner.shutdown();
                                           if (!stopped.has_value())
                                           {
                                               return Result<SceneInstanceHandle>::failure(*stopped.try_error());
                                           }
                                           return Result<SceneInstanceHandle>::failure(
                                               {ErrorCategory::InvalidState, "Test.stopped"});
                                       }
                                       return instantiate_prefab(a_projectile, a_owner);
                                   });
    return attempts == 2 && !pool.has_value() && pool.try_error()->operation == "ObjectPool.world_stopped";
}

/// @brief 空き Slot 一個分だけを再利用し、二個目の World 容量不足で増設を巻き戻す
bool check_storage_failure(const Prefab &a_projectile)
{
    constexpr std::size_t k_budget = 8 * 1024 * 1024;
    auto allocator = MemoryAllocator::create({k_budget});
    CHECK(allocator.has_value());
    const auto *account = allocator.try_value()->get();
    auto created = World::create(allocator.take_value());
    CHECK(created.has_value());
    auto world = created.take_value();
    auto warm = instantiate_prefab(a_projectile, *world);
    CHECK(warm.has_value() && world->destroy_scene_instance(*warm.try_value()).has_value());
    auto result = create_prefab_pool(a_projectile, *world, {0, 2, 2});
    CHECK(result.has_value());
    auto pool = result.take_value();
    auto blocker = account->allocate(k_budget - account->statistics().allocatedBytes);
    CHECK(blocker.has_value());
    auto failed = pool->acquire();
    CHECK(!failed.has_value() && failed.try_error()->operation == "World.create_entity.storage");
    CHECK(matches(*pool, 0, 0, 0) && visible(*world, 0));
    // Script からの遅延増設が失敗しても、次の取得要求が届くまで再試行しない
    const auto empty = pool->acquire_ready();
    CHECK(empty.has_value() && !empty.try_value()->instance.world && !pool->replenish().has_value());
    CHECK(pool->replenish().has_value() && matches(*pool, 0, 0, 0));
    blocker.try_value()->reset();
    CHECK(pool->acquire_ready().has_value() && pool->replenish().has_value());
    auto retry = pool->acquire_ready();
    CHECK(retry.has_value() && matches(*pool, 1, 1, 0, 1) && visible(*world, 1));
    CHECK(pool->release(*retry.try_value()).has_value() && pool->collect_returns().has_value());
    const auto before = account->statistics();
    for (int iteration = 0; iteration < 1024; ++iteration)
    {
        auto current = pool->acquire();
        CHECK(current.has_value() && current.try_value()->instance.index == retry.try_value()->instance.index);
        CHECK(!pool->release(*retry.try_value()).has_value());
        CHECK(pool->release(*current.try_value()).has_value() && pool->collect_returns().has_value());
    }
    const auto after = account->statistics();
    CHECK(before.allocatedBytes == after.allocatedBytes && before.allocationCount == after.allocationCount);
    return matches(*pool, 2, 0, 0, 1) && visible(*world, 0);
}

/// @brief 同じ構成のままの再利用と、貸出中に型を増減した場合の両方で初期値へ戻す
bool check_reset(const Prefab &a_target)
{
    auto descriptor = a_target.objects().descriptor();
    auto &root = descriptor.objects.front();
    root.mesh.emplace().assetId = "c0329000-c000-4000-8000-000000000001";
    root.mesh->animation.emplace();
    root.effect.emplace().effectAssetId = "c0329000-c000-4000-8000-000000000002";
    root.audioSource.emplace().clipAssetId = "c0329000-c000-4000-8000-000000000003";
    root.audioSource->volume = 0.25f;
    auto prefab = Prefab::create(std::move(descriptor));
    auto created = World::create();
    CHECK(prefab.has_value() && created.has_value());
    auto world = created.take_value();
    auto made = create_prefab_pool(*prefab.try_value(), *world, {1, 0, 1});
    CHECK(made.has_value() && world->initialize().has_value());
    auto pool = made.take_value();
    const EffectEmitterDesc emitter;
    const auto snapshot = [&]
    {
        return extract_render_scene(*world, false, SceneCameraSource::Main, {}, {}, [&](std::string_view)
                                    { return Result<std::span<const EffectEmitterDesc>>::success({&emitter, 1}); });
    };
    std::uint64_t previous = 0;
    std::stop_token audioOwner;
    for (int i = 0; i < 4; ++i)
    {
        auto acquired = pool->acquire();
        CHECK(acquired.has_value() && world->update(1ms).has_value());
        const auto lease = acquired.take_value();
        auto id = world->find_by_id(lease.instance, k_root);
        auto child = world->find_by_id(lease.instance, k_child);
        CHECK(id.has_value() && child.has_value());
        const auto entity = id.take_value();
        const auto nested = child.take_value();
        const auto pose = world->current_world_pose(nested);
        CHECK(pose.has_value() && pose.try_value()->position.x == 3);
        auto next = world->pool_stop_token(entity);
        CHECK(next.has_value() && next.try_value()->stop_possible() && !next.try_value()->stop_requested());
        CHECK(i == 0 || (audioOwner.stop_requested() && audioOwner != *next.try_value()));
        audioOwner = next.take_value();
        auto sound = world->get_component<AudioSourceComponent>(entity);
        auto effect = world->get_component<EffectComponent>(entity);
        auto mesh = world->get_component<MeshRendererComponent>(entity);
        auto light = world->find_component<PointLightComponent>(entity);
        CHECK(sound.has_value() && effect.has_value() && mesh.has_value() && light.has_value() && !*light.try_value());
        auto &audio = **sound.try_value();
        auto &fx = **effect.try_value();
        auto &renderer = **mesh.try_value();
        CHECK(audio.isPlaying && audio.gain == 0.25f && audio.playGeneration == 0);
        CHECK(fx.ageSeconds == 0 && fx.parameters.empty() && fx.pendingEvents.empty() && !fx.isPaused &&
              fx.is_active());
        CHECK(renderer.animation() && renderer.animation()->elapsedSeconds == 0 && !renderer.base_color());
        const auto frame = snapshot();
        CHECK(frame.has_value() && frame.try_value()->effectEmitters.size() == 1);
        const auto key = frame.try_value()->effectEmitters.front().instanceKey;
        CHECK(key != previous);
        previous = key;
        audio.isPlaying = false;
        audio.gain = 0;
        ++audio.playGeneration;
        fx.ageSeconds = 3;
        fx.isPaused = true;
        fx.parameters.emplace_back("heat", 1.0f);
        fx.pendingEvents.push_back(EffectEvent::Completed);
        fx.set_active(false);
        CHECK(renderer.set_base_color(std::array{0.0f, 1.0f, 0.0f, 1.0f}).has_value());
        CHECK(renderer.advance_animation(0.5).has_value() && renderer.animation()->elapsedSeconds > 0);
        CHECK(world->set_parent(nested, {}).has_value());
        auto transform = world->get_component<TransformComponent>(entity);
        CHECK(transform.has_value() && (*transform.try_value())->set_local({{45, 0, 0}}).has_value());
        if (i == 1)
        {
            CHECK(world->remove_component<AudioSourceComponent>(entity).has_value());
            CHECK(world->add_component<PointLightComponent>(entity).has_value());
        }
        if (i == 3)
        {
            CHECK(world->shutdown().has_value() && audioOwner.stop_requested());
            break;
        }
        CHECK(pool->release(lease).has_value() && audioOwner.stop_requested());
        const auto hidden = snapshot();
        CHECK(hidden.has_value() && hidden.try_value()->effectEmitters.empty());
        CHECK(pool->collect_returns().has_value());
    }
    return true;
}

/// @brief 内部の経路と注視先だけを新世代に引き継ぎ、World からの選択は引き継がない
bool check_camera(const Prefab &a_target)
{
    auto descriptor = a_target.objects().descriptor();
    auto &track = descriptor.objects.back();
    track.isActive = true;
    track.spline.emplace();
    track.spline->points = {{{0, 0, 0}}, {{4, 0, 0}}};
    SceneObjectDescriptor camera;
    camera.name = "Camera";
    camera.objectId = k_camera;
    camera.camera.emplace();
    camera.camera->rail = SceneCameraRail{k_child, k_root, {0, 1, {0, 1, 0}, false, 0}};
    descriptor.objects.push_back(camera);
    auto prefab = Prefab::create(std::move(descriptor));
    CHECK(prefab.has_value());
    auto created = World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    CHECK(world->add_system(std::make_unique<CameraRailSystem>()).has_value());
    auto result = create_prefab_pool(*prefab.try_value(), *world, {1, 0, 1});
    CHECK(result.has_value());
    auto pool = result.take_value();
    auto first = pool->acquire();
    CHECK(first.has_value() && world->initialize().has_value());
    auto selected = world->find_by_id(first.try_value()->instance, k_camera);
    CHECK(selected.has_value() && world->set_main_camera(*selected.try_value()).has_value());
    CHECK(pool->release(*first.try_value()).has_value() && pool->collect_returns().has_value());
    auto next = pool->acquire();
    CHECK(next.has_value() && world->update(100ms).has_value());
    const auto main = world->main_camera();
    CHECK(main.has_value() && !*main.try_value() && !world->set_main_camera(*selected.try_value()).has_value());
    auto current = world->find_by_id(next.try_value()->instance, k_camera);
    CHECK(current.has_value());
    auto pose = world->current_world_pose(*current.try_value());
    CHECK(pose.has_value() && pose.try_value()->position.x > 3.05f && pose.try_value()->position.y == 1);
    return true;
}
} // namespace

/// @brief 通常 Prefab と同じ実体化経路で、複数プールの所有権を検証する
int main()
{
    auto target = make_prefab(true);
    auto projectile = make_prefab(false);
    return target.has_value() && projectile.has_value() && check_leases(*target.try_value(), *projectile.try_value()) &&
                   check_rollback(*projectile.try_value()) && check_storage_failure(*projectile.try_value()) &&
                   check_camera(*target.try_value()) && check_reset(*target.try_value()) &&
                   check_world_stop(*projectile.try_value())
               ? 0
               : 1;
}

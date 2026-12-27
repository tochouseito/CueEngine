#include <Runtime/World.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <functional>
#include <latch>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <Memory/MemoryAllocator.h>
#include <Runtime/Components/TransformComponent.h>

namespace cue::tests
{
int g_initializations = 0;

/// @brief World の生成・削除時に Component 初期化が重複しないか観測する
struct WorldNumber final : ecs::IComponentTag
{
    int value = 0;
    /// @brief 追加時の初期化だけを数える
    void initialize() override
    {
        ++g_initializations;
    }
};

/// @brief World の Multi Component の借用と削除を確認する
struct WorldTag final : ecs::IComponentTag
{
    int value = 0;
};
} // namespace cue::tests

namespace cue::ecs
{
template <> struct IsMultiComponent<tests::WorldTag> : std::true_type
{
};
} // namespace cue::ecs

namespace
{
using cue::EntityHandle;
using cue::Result;
using cue::SceneInstanceHandle;
using cue::TransformComponent;
using cue::World;
using cue::WorldCommandBuffer;
using cue::WorldSystemAccess;
using cue::WorldSystemDesc;
using cue::WorldSystemPhase;
using cue::WorldUpdateContext;
using cue::tests::WorldNumber;
using cue::tests::WorldTag;
using namespace std::chrono_literals;

#define CUE_WORLD_CHECK(...)                                                                                           \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "World test failed at line %d: %s\n", __LINE__, #__VA_ARGS__);                        \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief Lifecycle の順序と失敗を外部の観測値へ記録する
class CallbackSystem final : public cue::WorldSystem
{
  public:
    /// @brief Callback を所有する。捕捉した Test 値は World の停止まで生存させる
    CallbackSystem(std::function<Result<void>(World &, const WorldUpdateContext &)> a_update = {},
                   std::function<Result<void>(World &)> a_initialize = {},
                   std::function<Result<void>(World &)> a_shutdown = {}, WorldSystemDesc a_desc = {})
        : m_update(std::move(a_update)), m_initialize(std::move(a_initialize)), m_shutdown(std::move(a_shutdown)),
          m_desc(std::move(a_desc))
    {
    }
    /// @brief Test が指定した Component 権限と実行依存を登録する
    WorldSystemDesc describe() const override
    {
        return m_desc;
    }
    /// @brief 初期化 Callback がなければ成功する
    Result<void> initialize(World &a_world) override
    {
        return m_initialize ? m_initialize(a_world) : Result<void>::success();
    }
    /// @brief 更新 Callback がなければ成功する
    Result<void> update(World &a_world, const WorldUpdateContext &a_context) override
    {
        return m_update ? m_update(a_world, a_context) : Result<void>::success();
    }
    /// @brief 部分初期化の失敗時も停止 Callback を実行する
    Result<void> shutdown(World &a_world) override
    {
        return m_shutdown ? m_shutdown(a_world) : Result<void>::success();
    }

  private:
    std::function<Result<void>(World &, const WorldUpdateContext &)> m_update;
    std::function<Result<void>(World &)> m_initialize;
    std::function<Result<void>(World &)> m_shutdown;
    WorldSystemDesc m_desc;
};

/// @brief 同じ Scene の ID / 名前を Instance 内へ閉じ、曖昧な名前・重複 ID を拒否する
int test_instances_and_handles()
{
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    auto first = world->create_scene_instance("RotateCube.scene");
    auto second = world->create_scene_instance("RotateCube.scene");
    CUE_WORLD_CHECK(first.has_value() && second.has_value());
    const auto a = *first.try_value();
    const auto b = *second.try_value();
    auto cubeA = world->create_entity(a, "cube-id", "Cube");
    auto cubeB = world->create_entity(b, "cube-id", "Cube");
    CUE_WORLD_CHECK(cubeA.has_value() && cubeB.has_value() && *cubeA.try_value() != *cubeB.try_value());
    auto scoped = world->find_by_name(b, "Cube");
    CUE_WORLD_CHECK(scoped.has_value() && *scoped.try_value() == *cubeB.try_value());
    auto duplicate = world->create_entity(b, "cube-id", "Other");
    CUE_WORLD_CHECK(!duplicate.has_value());
    auto another = world->create_entity(b, "other-id", "Cube");
    CUE_WORLD_CHECK(another.has_value());
    auto ambiguous = world->find_by_name(b, "Cube");
    auto byId = world->find_by_id(b, "cube-id");
    CUE_WORLD_CHECK(!ambiguous.has_value() && ambiguous.try_error()->category == cue::ErrorCategory::InvalidState);
    CUE_WORLD_CHECK(byId.has_value() && *byId.try_value() == *cubeB.try_value());
    const auto stale = *cubeA.try_value();
    CUE_WORLD_CHECK(world->destroy_entity(stale).has_value());
    auto replacement = world->create_entity(a, "cube-id", "Cube");
    CUE_WORLD_CHECK(replacement.has_value() && replacement.try_value()->index == stale.index &&
                    replacement.try_value()->generation != stale.generation);
    // Slot を再利用しても生成順に並び替えず、Scene 指定時にも同じ順序の部分列を返す
    const auto allEntities = world->entities();
    const auto secondEntities = world->entities(b);
    CUE_WORLD_CHECK(allEntities.has_value() && allEntities.try_value()->size() == 3);
    CUE_WORLD_CHECK(secondEntities.has_value() && secondEntities.try_value()->size() == 2);
    CUE_WORLD_CHECK(allEntities.try_value()->front() == *replacement.try_value());
    CUE_WORLD_CHECK((*allEntities.try_value())[1] == *cubeB.try_value() &&
                    (*allEntities.try_value())[2] == *another.try_value());
    CUE_WORLD_CHECK(secondEntities.try_value()->front() == *cubeB.try_value() &&
                    secondEntities.try_value()->back() == *another.try_value());
    auto staleAlive = world->is_alive(stale);
    CUE_WORLD_CHECK(staleAlive.has_value() && !*staleAlive.try_value());
    CUE_WORLD_CHECK(!world->add_component<WorldNumber>(stale).has_value());
    auto foreignCreated = World::create();
    CUE_WORLD_CHECK(foreignCreated.has_value());
    auto foreign = foreignCreated.take_value();
    CUE_WORLD_CHECK(!foreign->get_component<WorldNumber>(*replacement.try_value()).has_value());
    auto forged = *replacement.try_value();
    ++forged.generation;
    CUE_WORLD_CHECK(!world->destroy_entity(forged).has_value());
    CUE_WORLD_CHECK(world->destroy_scene_instance(b).has_value());
    auto aliveA = world->is_alive(*replacement.try_value());
    auto aliveB = world->is_alive(*cubeB.try_value());
    CUE_WORLD_CHECK(aliveA.has_value() && *aliveA.try_value() && aliveB.has_value() && !*aliveB.try_value());
    auto replacementScene = world->create_scene_instance("RotateCube.scene");
    CUE_WORLD_CHECK(replacementScene.has_value() && replacementScene.try_value()->index == b.index &&
                    replacementScene.try_value()->generation != b.generation);
    CUE_WORLD_CHECK(!world->find_by_id(b, "cube-id").has_value());
    const auto oldEntities = world->entities(b);
    CUE_WORLD_CHECK(!oldEntities.has_value() && oldEntities.try_error()->operation == "World.entities.instance");
    const auto emptyScene = world->entities(*replacementScene.try_value());
    CUE_WORLD_CHECK(emptyScene.has_value() && emptyScene.try_value()->empty());
    CUE_WORLD_CHECK(!world->create_scene_instance(std::string_view("bad\0id", 6)).has_value());
    CUE_WORLD_CHECK(!world->create_entity(a, "", "Name").has_value());
    CUE_WORLD_CHECK(world->shutdown().has_value() && world->shutdown().has_value());
    auto stopped = world->is_alive(*replacement.try_value());
    CUE_WORLD_CHECK(stopped.has_value() && !*stopped.try_value());
    return 0;
}

/// @brief Instance ごとの Transform 更新・行列同期・無効値の非破壊性を確認する
int test_transform_and_systems()
{
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    auto a = world->create_scene_instance("Sample");
    auto b = world->create_scene_instance("Sample");
    CUE_WORLD_CHECK(a.has_value() && b.has_value());
    auto first = world->create_entity(*a.try_value(), "cube", "Cube");
    auto second = world->create_entity(*b.try_value(), "cube", "Cube");
    CUE_WORLD_CHECK(first.has_value() && second.has_value());
    CUE_WORLD_CHECK(world->add_component<TransformComponent>(*first.try_value()).has_value());
    CUE_WORLD_CHECK(world->add_component<TransformComponent>(*second.try_value()).has_value());
    bool timeCorrect = false;
    auto system = std::make_unique<CallbackSystem>(
        [&](World &a_world, const WorldUpdateContext &a_context)
        {
            timeCorrect = a_context.deltaTime == 500ms && a_context.tick == 1;
            auto target = a_world.find_by_id(*b.try_value(), "cube");
            if (!target.has_value())
                return Result<void>::failure(*target.try_error());
            auto component = a_world.get_component<TransformComponent>(*target.try_value());
            if (!component.has_value())
                return Result<void>::failure(*component.try_error());
            auto value = (*component.try_value())->local();
            value.position = {10, 20, 30};
            auto rotation = cue::math::rotation_axis_angle(cue::math::float3{0, 0, 1}, cue::math::k_pi<float> / 2.0f);
            if (!rotation.has_value())
                return Result<void>::failure(*rotation.try_error());
            value.rotation = *rotation.try_value();
            return (*component.try_value())->set_local(value);
        });
    CUE_WORLD_CHECK(world->add_system(std::move(system)).has_value());
    CUE_WORLD_CHECK(world->initialize().has_value());
    CUE_WORLD_CHECK(world->update(500ms).has_value() && timeCorrect);
    auto transformA = world->get_component<TransformComponent>(*first.try_value());
    auto transformB = world->get_component<TransformComponent>(*second.try_value());
    CUE_WORLD_CHECK(transformA.has_value() && transformB.has_value());
    CUE_WORLD_CHECK((*transformA.try_value())->world_matrix() == cue::math::float4x4{});
    CUE_WORLD_CHECK(!(*transformB.try_value())->is_dirty());
    auto point = cue::math::transform_point(cue::math::float3{1, 0, 0}, (*transformB.try_value())->world_matrix());
    CUE_WORLD_CHECK(point.has_value() &&
                    cue::math::nearly_equal(*point.try_value(), cue::math::float3{10, 21, 30}, 1e-5f));
    auto invalid = (*transformB.try_value())->local();
    invalid.position.x = std::numeric_limits<float>::quiet_NaN();
    CUE_WORLD_CHECK(!(*transformB.try_value())->set_local(invalid).has_value());
    CUE_WORLD_CHECK((*transformB.try_value())->local().position.x == 10 && !(*transformB.try_value())->is_dirty());
    CUE_WORLD_CHECK(!world->update(-1ns).has_value());
    CUE_WORLD_CHECK(!world->initialize().has_value());
    CUE_WORLD_CHECK(world->shutdown().has_value());
    return 0;
}

/// @brief 同順位の登録順・停止の逆順・初期化を開始していない System の扱いを確認する
int test_system_order()
{
    std::vector<int> order;
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    for (const auto [id, priority] : {std::pair{1, 20}, std::pair{2, 5}, std::pair{3, 20}})
    {
        auto system = std::make_unique<CallbackSystem>(
            [&, id](World &, const WorldUpdateContext &)
            {
                order.push_back(id + 10);
                return Result<void>::success();
            },
            [&, id](World &)
            {
                order.push_back(id);
                return Result<void>::success();
            },
            [&, id](World &)
            {
                order.push_back(id + 20);
                return Result<void>::success();
            });
        CUE_WORLD_CHECK(world->add_system(std::move(system), priority).has_value());
    }
    CUE_WORLD_CHECK(!world->update(1ms).has_value());
    CUE_WORLD_CHECK(world->initialize().has_value() && world->update(1ms).has_value());
    CUE_WORLD_CHECK(!world->add_system(std::make_unique<CallbackSystem>()).has_value());
    CUE_WORLD_CHECK(world->shutdown().has_value() && world->shutdown().has_value());
    CUE_WORLD_CHECK(order == std::vector<int>{2, 1, 3, 12, 11, 13, 23, 21, 22});
    return 0;
}

/// @brief Query の借用中は物理削除せず、予約追加を次の確定後から公開する
int test_deferred_mutations()
{
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    auto instance = world->create_scene_instance("Scene");
    CUE_WORLD_CHECK(instance.has_value());
    auto victim = world->create_entity(*instance.try_value(), "victim", "Victim");
    auto keeper = world->create_entity(*instance.try_value(), "keeper", "Keeper");
    CUE_WORLD_CHECK(victim.has_value() && keeper.has_value());
    CUE_WORLD_CHECK(world->add_component<WorldNumber>(*victim.try_value()).has_value());
    CUE_WORLD_CHECK(world->add_component<WorldNumber>(*keeper.try_value()).has_value());
    const auto initializations = cue::tests::g_initializations;
    bool sawSafeReference = false;
    bool directRejected = false;
    int nested = 0;
    EntityHandle spawned{};
    bool ran = false;
    auto system = std::make_unique<CallbackSystem>(
        [&](World &a_world, const WorldUpdateContext &)
        {
            if (ran)
                return Result<void>::success();
            ran = true;
            directRejected = !a_world.create_scene_instance("Direct").has_value() && !a_world.shutdown().has_value() &&
                             !a_world.update(1ms).has_value();
            return a_world.for_each<WorldNumber>(
                [&](EntityHandle a_entity, WorldNumber &a_number)
                {
                    ++a_number.value;
                    if (a_entity != *victim.try_value())
                        return Result<void>::success();
                    directRejected &= !a_world.add_component<WorldTag>(a_entity).has_value();
                    auto removed = a_world.remove_component<WorldNumber>(a_entity);
                    if (!removed.has_value())
                        return removed;
                    auto destroyed = a_world.destroy_entity(a_entity);
                    if (!destroyed.has_value())
                        return destroyed;
                    auto alive = a_world.is_alive(a_entity);
                    sawSafeReference = alive.has_value() && !*alive.try_value() && a_number.value == 1;
                    return a_world.defer(
                        [&](World &a_deferred)
                        {
                            auto object = a_deferred.create_entity(*instance.try_value(), "spawned", "Spawned");
                            if (!object.has_value())
                                return Result<void>::failure(*object.try_error());
                            spawned = *object.try_value();
                            auto number = a_deferred.add_component<WorldNumber>(spawned);
                            if (!number.has_value())
                                return Result<void>::failure(*number.try_error());
                            (*number.try_value())->value = 77;
                            return a_deferred.defer(
                                [&](World &)
                                {
                                    ++nested;
                                    return Result<void>::success();
                                });
                        });
                });
        });
    CUE_WORLD_CHECK(world->add_system(std::move(system)).has_value());
    CUE_WORLD_CHECK(world->initialize().has_value() && world->update(16ms).has_value());
    CUE_WORLD_CHECK(sawSafeReference && directRejected && nested == 1);
    auto newNumber = world->get_component<WorldNumber>(spawned);
    auto keptNumber = world->get_component<WorldNumber>(*keeper.try_value());
    CUE_WORLD_CHECK(newNumber.has_value() && (*newNumber.try_value())->value == 77);
    CUE_WORLD_CHECK(keptNumber.has_value() && (*keptNumber.try_value())->value == 1);
    CUE_WORLD_CHECK(spawned.index == victim.try_value()->index && spawned.generation != victim.try_value()->generation);
    CUE_WORLD_CHECK(cue::tests::g_initializations == initializations + 1);
    CUE_WORLD_CHECK(world->shutdown().has_value());
    return 0;
}

/// @brief Multi の借用、Inactive Query、Instance 単位の遅延破棄を確認する
int test_multi_and_instance_retirement()
{
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    auto instance = world->create_scene_instance("Scene");
    CUE_WORLD_CHECK(instance.has_value());
    auto first = world->create_entity(*instance.try_value(), "a", "A");
    auto second = world->create_entity(*instance.try_value(), "b", "B");
    CUE_WORLD_CHECK(first.has_value() && second.has_value());
    CUE_WORLD_CHECK(world->add_component<WorldTag>(*first.try_value()).has_value());
    CUE_WORLD_CHECK(world->add_component<WorldTag>(*first.try_value()).has_value());
    CUE_WORLD_CHECK(world->add_component<WorldNumber>(*first.try_value()).has_value());
    CUE_WORLD_CHECK(world->add_component<WorldNumber>(*second.try_value()).has_value());
    auto tags = world->get_components<WorldTag>(*first.try_value());
    CUE_WORLD_CHECK(tags.has_value() && tags.try_value()->size() == 2);
    (*tags.try_value())[0].value = 12;
    (*tags.try_value())[1].value = 34;
    CUE_WORLD_CHECK(world->set_active(*second.try_value(), false).has_value());
    int updates = 0;
    CUE_WORLD_CHECK(world
                        ->for_each<WorldNumber>(
                            [&](EntityHandle, WorldNumber &)
                            {
                                ++updates;
                                return Result<void>::success();
                            })
                        .has_value());
    CUE_WORLD_CHECK(updates == 1);
    CUE_WORLD_CHECK(world->initialize().has_value());
    CUE_WORLD_CHECK(world
                        ->for_each<WorldNumber>(
                            [&](EntityHandle, WorldNumber &)
                            {
                                auto result = world->destroy_scene_instance(*instance.try_value());
                                auto alive = world->is_alive(*instance.try_value());
                                if (!result.has_value() || !alive.has_value() || *alive.try_value())
                                    return Result<void>::failure(
                                        {cue::ErrorCategory::InvalidState, "test.instance_retirement"});
                                return Result<void>::success();
                            })
                        .has_value());
    auto beforeCommit = world->is_alive(*first.try_value());
    CUE_WORLD_CHECK(beforeCommit.has_value() && !*beforeCommit.try_value());
    CUE_WORLD_CHECK(world->update(1ms).has_value());
    auto another = world->create_scene_instance("Scene");
    CUE_WORLD_CHECK(another.has_value() && another.try_value()->generation != instance.try_value()->generation);
    CUE_WORLD_CHECK(world->shutdown().has_value());
    return 0;
}

/// @brief 部分初期化・Callback 例外・停止失敗でも回収し、最初の原因を維持する
int test_failure_cleanup()
{
    for (const bool throwDuringUpdate : {false, true})
    {
        std::vector<int> stopped;
        bool cleanupRead = false;
        bool laterUpdated = false;
        auto created = World::create();
        CUE_WORLD_CHECK(created.has_value());
        auto world = created.take_value();
        auto instance = world->create_scene_instance("Scene");
        CUE_WORLD_CHECK(instance.has_value());
        auto entity = world->create_entity(*instance.try_value(), "id", "Name");
        CUE_WORLD_CHECK(entity.has_value() && world->add_component<WorldNumber>(*entity.try_value()).has_value());
        auto first = std::make_unique<CallbackSystem>(
            std::function<Result<void>(World &, const WorldUpdateContext &)>{}, std::function<Result<void>(World &)>{},
            [&](World &a_world)
            {
                stopped.push_back(1);
                cleanupRead = a_world.get_component<WorldNumber>(*entity.try_value()).has_value();
                return Result<void>::success();
            });
        auto failing = std::make_unique<CallbackSystem>(
            [&](World &, const WorldUpdateContext &) -> Result<void> { throw std::runtime_error("test failure"); },
            [&](World &)
            {
                return throwDuringUpdate
                           ? Result<void>::success()
                           : Result<void>::failure({cue::ErrorCategory::InvalidState, "test.initialize.failure"});
            },
            [&](World &)
            {
                stopped.push_back(2);
                return Result<void>::failure({cue::ErrorCategory::InvalidState, "test.shutdown.failure"});
            });
        auto later = std::make_unique<CallbackSystem>(
            [&](World &, const WorldUpdateContext &)
            {
                laterUpdated = true;
                return Result<void>::success();
            },
            std::function<Result<void>(World &)>{},
            [&](World &)
            {
                stopped.push_back(3);
                return Result<void>::success();
            });
        CUE_WORLD_CHECK(world->add_system(std::move(first)).has_value());
        CUE_WORLD_CHECK(world->add_system(std::move(failing)).has_value());
        CUE_WORLD_CHECK(world->add_system(std::move(later)).has_value());
        auto initialized = world->initialize();
        if (throwDuringUpdate)
        {
            CUE_WORLD_CHECK(initialized.has_value());
            CUE_WORLD_CHECK(!world->update(1ms).has_value());
        }
        else
            CUE_WORLD_CHECK(!initialized.has_value());
        CUE_WORLD_CHECK(!world->update(1ms).has_value() && !laterUpdated);
        auto shutdown = world->shutdown();
        CUE_WORLD_CHECK(!shutdown.has_value() && cleanupRead);
        CUE_WORLD_CHECK(shutdown.try_error()->operation ==
                        (throwDuringUpdate ? "World.update.exception" : "test.initialize.failure"));
        CUE_WORLD_CHECK(stopped == (throwDuringUpdate ? std::vector<int>{3, 2, 1} : std::vector<int>{2, 1}));
        auto again = world->shutdown();
        CUE_WORLD_CHECK(!again.has_value() && stopped.size() == (throwDuringUpdate ? 3u : 2u));
    }
    return 0;
}

/// @brief 別 Thread の操作を拒否し、無限に増える予約を上限で停止する
int test_thread_and_deferred_limit()
{
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    bool rejected = false;
    std::thread other(
        [&]
        {
            auto result = world->create_scene_instance("WrongThread");
            rejected = !result.has_value() && result.try_error()->category == cue::ErrorCategory::WrongThread;
        });
    other.join();
    CUE_WORLD_CHECK(rejected);
    int count = 0;
    std::function<Result<void>(World &)> repeat;
    repeat = [&](World &a_world)
    {
        ++count;
        return a_world.defer(repeat);
    };
    CUE_WORLD_CHECK(world->defer(repeat).has_value());
    auto initialized = world->initialize();
    CUE_WORLD_CHECK(!initialized.has_value() && initialized.try_error()->operation == "World.deferred_limit" &&
                    count == 4096);
    auto stopped = world->shutdown();
    CUE_WORLD_CHECK(!stopped.has_value());
    return 0;
}
/// @brief 更新失敗後の停止処理でも、全 Entity の回収走査を途中で打ち切らない
int test_failed_world_shutdown_query()
{
    int cleaned = 0;
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    auto instance = world->create_scene_instance("Scene");
    CUE_WORLD_CHECK(instance.has_value());
    for (const auto *name : {"a", "b", "c"})
    {
        auto entity = world->create_entity(*instance.try_value(), name, name);
        CUE_WORLD_CHECK(entity.has_value() && world->add_component<WorldNumber>(*entity.try_value()).has_value());
    }
    auto system = std::make_unique<CallbackSystem>(
        [](World &, const WorldUpdateContext &)
        { return Result<void>::failure({cue::ErrorCategory::InvalidState, "test.update.failure"}); },
        std::function<Result<void>(World &)>{},
        [&](World &a_world)
        {
            return a_world.for_each<WorldNumber>(
                [&](EntityHandle, WorldNumber &)
                {
                    ++cleaned;
                    return Result<void>::success();
                });
        });
    CUE_WORLD_CHECK(world->add_system(std::move(system)).has_value());
    CUE_WORLD_CHECK(world->initialize().has_value() && !world->update(1ms).has_value());
    auto stopped = world->shutdown();
    CUE_WORLD_CHECK(!stopped.has_value() && stopped.try_error()->operation == "test.update.failure" && cleaned == 3);
    return 0;
}
/// @brief 疎な Query が Slot 順と Callback 中の可視性、失敗時の停止契約を維持する
int test_sparse_query()
{
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    const auto instance = world->create_scene_instance("Sparse Query");
    CUE_WORLD_CHECK(instance.has_value());
    std::array<EntityHandle, 48> handles{};
    for (std::size_t index = 0; index < handles.size(); ++index)
    {
        const auto entity = world->create_entity(*instance.try_value(), std::to_string(index), "Fixture");
        CUE_WORLD_CHECK(entity.has_value());
        handles[index] = *entity.try_value();
    }

    // ECS ID は後入れ先出し、World Slot は最小の空きから再利用するため両者の対応が入れ替わる
    const auto previous = handles[2];
    CUE_WORLD_CHECK(world->destroy_entity(handles[2]).has_value() && world->destroy_entity(handles[37]).has_value());
    for (const auto index : {2u, 37u})
    {
        const auto entity = world->create_entity(*instance.try_value(), std::to_string(index), "Reused");
        CUE_WORLD_CHECK(entity.has_value() && entity.try_value()->index == index &&
                        entity.try_value()->generation != handles[index].generation);
        handles[index] = *entity.try_value();
    }
    const auto previousAlive = world->is_alive(previous);
    CUE_WORLD_CHECK(previousAlive.has_value() && !*previousAlive.try_value());

    // 追加順を逆にし、複数の Archetype にまたがる候補が Slot 順になることを確認する
    for (const auto index : {37u, 31u, 11u, 7u, 2u})
    {
        auto number = world->add_component<WorldNumber>(handles[index]);
        CUE_WORLD_CHECK(number.has_value() && world->add_component<TransformComponent>(handles[index]).has_value());
        (*number.try_value())->set_active(index != 11);
    }
    CUE_WORLD_CHECK(world->add_component<WorldTag>(handles[37]).has_value());
    CUE_WORLD_CHECK(world->add_component<WorldNumber>(handles[42]).has_value());
    CUE_WORLD_CHECK(world->set_active(handles[7], false).has_value() && world->initialize().has_value());

    const std::vector expected{handles[2], handles[7], handles[37]};
    std::vector<EntityHandle> visited;
    std::vector<EntityHandle> nestedVisited;
    auto query = world->for_each<WorldNumber, TransformComponent>(
        [&](EntityHandle a_entity, WorldNumber &a_number, TransformComponent &) -> Result<void>
        {
            visited.push_back(a_entity);
            if (a_entity == handles[2])
            {
                if (!world->set_active(handles[7], true).has_value() || !world->destroy_entity(handles[31]).has_value())
                {
                    return Result<void>::failure({cue::ErrorCategory::Fatal, "Fixture.mutation"});
                }
                if (!world->remove_component<TransformComponent>(handles[7]).has_value())
                {
                    return Result<void>::failure({cue::ErrorCategory::Fatal, "Fixture.defer_component_removal"});
                }
                auto nested = world->for_each<WorldNumber, TransformComponent>(
                    [&](EntityHandle a_nested, WorldNumber &, TransformComponent &)
                    {
                        nestedVisited.push_back(a_nested);
                        return Result<void>::success();
                    });
                if (!nested.has_value() || world->add_component<WorldTag>(handles[2]).has_value())
                {
                    return Result<void>::failure({cue::ErrorCategory::Fatal, "Fixture.query_reentry"});
                }
                a_number.value = 10;
            }
            return Result<void>::success();
        });
    CUE_WORLD_CHECK(query.has_value() && visited == expected && nestedVisited == expected);
    CUE_WORLD_CHECK(world->update(1ms).has_value());
    const auto retiredAlive = world->is_alive(handles[31]);
    CUE_WORLD_CHECK(retiredAlive.has_value() && !*retiredAlive.try_value());
    const auto removed = world->find_component<TransformComponent>(handles[7]);
    CUE_WORLD_CHECK(removed.has_value() && !*removed.try_value());
    const auto number = world->get_component<WorldNumber>(handles[2]);
    CUE_WORLD_CHECK(number.has_value() && (*number.try_value())->value == 10);

    visited.clear();
    query = world->for_each<TransformComponent, WorldNumber>(
        [&](EntityHandle a_entity, TransformComponent &, WorldNumber &)
        {
            visited.push_back(a_entity);
            return Result<void>::success();
        });
    CUE_WORLD_CHECK(query.has_value() && visited == std::vector{handles[2], handles[37]});

    visited.clear();
    query = world->for_each<WorldNumber, TransformComponent>(
        [&](EntityHandle a_entity, WorldNumber &, TransformComponent &)
        {
            visited.push_back(a_entity);
            return Result<void>::failure({cue::ErrorCategory::InvalidState, "Fixture.query_failed"});
        });
    CUE_WORLD_CHECK(!query.has_value() && query.try_error()->operation == "Fixture.query_failed" &&
                    visited == std::vector{handles[2]});
    const auto stopped = world->shutdown();
    CUE_WORLD_CHECK(!stopped.has_value() && stopped.try_error()->operation == "Fixture.query_failed");
    return 0;
}
/// @brief 同じ Component へ書き込む System の依存順と、const 借用・確定時の権限を検証する
int test_system_access_and_schedule()
{
    std::vector<std::string> initialized;
    std::vector<std::string> updated;
    std::vector<std::string> stopped;
    int observed = 0;
    bool deferredChecked = false;
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    const auto scene = world->create_scene_instance("Scheduling");
    CUE_WORLD_CHECK(scene.has_value());
    const auto object = world->create_entity(*scene.try_value(), "number", "Number");
    CUE_WORLD_CHECK(object.has_value());
    const auto handle = *object.try_value();
    CUE_WORLD_CHECK(world->add_component<WorldNumber>(handle).has_value() &&
                    world->add_component<WorldTag>(handle).has_value() &&
                    world->add_component<TransformComponent>(handle).has_value());

    const auto registerSystem = [&](WorldSystemDesc a_desc, std::int32_t a_priority, auto a_update)
    {
        const auto id = a_desc.id;
        return world->add_system(std::make_unique<CallbackSystem>(
            [&, id, a_update](World &a_world, const WorldUpdateContext &)
            {
                updated.push_back(id);
                return a_update(a_world);
            },
            [&, id](World &)
            {
                initialized.push_back(id);
                return Result<void>::success();
            },
            [&, id](World &)
            {
                stopped.push_back(id);
                return Result<void>::success();
            }, std::move(a_desc)), a_priority);
    };
    const auto noOp = [](World &) { return Result<void>::success(); };
    const WorldSystemAccess writer{.writes = WorldSystemAccess::types<WorldNumber>()};
    CUE_WORLD_CHECK(registerSystem({.id = "read", .phase = WorldSystemPhase::PostUpdate, .after = {"double"},
        .access = WorldSystemAccess{.reads = WorldSystemAccess::types<WorldNumber, WorldTag>(),
                                    .writes = WorldSystemAccess::types<TransformComponent>()}}, 0,
        [&](World &a_world) -> Result<void>
        {
            const auto tags = a_world.get_components<const WorldTag>(handle);
            const auto writableTags = a_world.get_components<WorldTag>(handle);
            const auto denied = a_world.get_component<WorldNumber>(handle);
            const auto removal = a_world.remove_component<WorldNumber>(handle);
            const auto mutableQuery = a_world.for_each<WorldNumber>(
                [](EntityHandle, WorldNumber &) { return Result<void>::success(); });
            if (!tags.has_value() || tags.try_value()->size() != 1 || writableTags.has_value() ||
                denied.has_value() || removal.has_value() || mutableQuery.has_value() ||
                mutableQuery.try_error()->operation != "World.system_write_not_declared")
            {
                return Result<void>::failure({cue::ErrorCategory::Fatal, "Fixture.system_access"});
            }
            auto read = a_world.for_each<const WorldNumber, TransformComponent>(
                [&](EntityHandle, auto &a_number, auto &a_transform)
                {
                    static_assert(std::is_same_v<decltype(a_number), const WorldNumber &>);
                    static_assert(std::is_same_v<decltype(a_transform), TransformComponent &>);
                    observed = a_number.value;
                    return Result<void>::success();
                });
            if (!read.has_value())
            {
                return read;
            }
            return a_world.defer(
                [&](World &a_deferred)
                {
                    const auto allowed = a_deferred.get_component<const WorldNumber>(handle);
                    const auto forbidden = a_deferred.find_component<WorldNumber>(handle);
                    deferredChecked = allowed.has_value() && !forbidden.has_value() &&
                                      forbidden.try_error()->operation == "World.system_write_not_declared";
                    return Result<void>::success();
                });
        }).has_value());
    CUE_WORLD_CHECK(registerSystem({.id = "double", .access = writer}, 0,
        [](World &a_world)
        {
            return a_world.for_each<WorldNumber>(
                [](EntityHandle, WorldNumber &a_number)
                {
                    a_number.value *= 2;
                    return Result<void>::success();
                });
        }).has_value());
    CUE_WORLD_CHECK(registerSystem({.id = "add", .before = {"double"}, .access = writer}, 10,
        [&](World &a_world) -> Result<void>
        {
            const auto denied = a_world.find_component<const TransformComponent>(handle);
            const auto read = a_world.get_component<const WorldNumber>(handle);
            if (denied.has_value() || denied.try_error()->operation != "World.system_read_not_declared" ||
                !read.has_value())
            {
                return Result<void>::failure({cue::ErrorCategory::Fatal, "Fixture.system_permissions"});
            }
            return a_world.for_each<WorldNumber>(
                [](EntityHandle, WorldNumber &a_number)
                {
                    a_number.value += 3;
                    return Result<void>::success();
                });
        }).has_value());
    CUE_WORLD_CHECK(registerSystem({.id = "prepare", .phase = WorldSystemPhase::PreUpdate}, 99, noOp).has_value());

    const std::vector<std::string> expected{"prepare", "add", "double", "read"};
    CUE_WORLD_CHECK(world->initialize().has_value() && initialized == expected);
    CUE_WORLD_CHECK(world->update(1ms).has_value() && updated == expected && observed == 6 && deferredChecked);
    CUE_WORLD_CHECK(world->get_component<WorldNumber>(handle).has_value());
    CUE_WORLD_CHECK(world->shutdown().has_value() &&
                    stopped == std::vector<std::string>(expected.rbegin(), expected.rend()));
    return 0;
}

/// @brief 不正な実行グラフは初期化と構造変更の確定を始める前に停止する
int test_invalid_system_schedule()
{
    const auto rejects = [](WorldSystemDesc a_first, WorldSystemDesc a_second, std::string_view a_expected)
    {
        bool ran = false;
        auto created = World::create();
        if (!created.has_value())
        {
            return false;
        }
        auto world = created.take_value();
        const auto mark = [&](World &)
        {
            ran = true;
            return Result<void>::success();
        };
        const auto add = [&](WorldSystemDesc a_desc)
        {
            return world->add_system(std::make_unique<CallbackSystem>(nullptr, mark, mark, std::move(a_desc)));
        };
        if (!world->defer(mark).has_value() || !add(std::move(a_first)).has_value() ||
            !add(std::move(a_second)).has_value())
        {
            return false;
        }
        const auto result = world->initialize();
        const auto stopped = world->shutdown();
        return !ran && !result.has_value() && result.try_error()->operation == a_expected &&
               !stopped.has_value() && stopped.try_error()->operation == a_expected;
    };
    CUE_WORLD_CHECK(rejects({.id = "A", .after = {"missing"}}, {.id = "B"}, "World.system_dependency_missing"));
    CUE_WORLD_CHECK(rejects({.id = "A", .after = {"B"}}, {.id = "B", .after = {"A"}},
                            "World.system_dependency_cycle"));
    CUE_WORLD_CHECK(rejects({.id = "A", .after = {"A"}}, {.id = "B"}, "World.system_dependency_cycle"));
    CUE_WORLD_CHECK(rejects({.id = "A"}, {.id = "A"}, "World.system_id_duplicate"));
    CUE_WORLD_CHECK(rejects({.id = "A", .phase = WorldSystemPhase::PreUpdate, .after = {"B"}}, {.id = "B"},
                            "World.system_dependency_phase"));
    return 0;
}
/// @brief Worker 完了順と異なる確定順で生成・削除し、再利用した Slot と借用中参照を守る
int test_typed_commands()
{
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    const auto scene = world->create_scene_instance("Commands");
    CUE_WORLD_CHECK(scene.has_value());
    const auto victim = world->create_entity(*scene.try_value(), "old", "Old");
    const auto keeper = world->create_entity(*scene.try_value(), "keep", "Keeper");
    CUE_WORLD_CHECK(victim.has_value() && keeper.has_value());
    const auto old = *victim.try_value();
    const auto keep = *keeper.try_value();
    const auto number = world->add_component<WorldNumber>(keep);
    CUE_WORLD_CHECK(world->add_component<WorldNumber>(old).has_value() && number.has_value());
    (*number.try_value())->value = 9;
    CUE_WORLD_CHECK(world->initialize().has_value());

    std::array<WorldCommandBuffer, 2> buffers;
    std::array<bool, 2> recorded{};
    bool wrongThreadRejected = false;
    std::latch secondRecorded(1);
    std::jthread second([&]
        {
            recorded[1] = buffers[1].add_component<WorldNumber>(keep).has_value() &&
                          buffers[1].remove_component<WorldNumber>(old).has_value() &&
                          buffers[1].add_component<WorldTag>(old).has_value() && buffers[1].destroy_entity(old).has_value();
            const auto submitted = world->defer_commands(buffers[1]);
            wrongThreadRejected = !submitted.has_value() &&
                                  submitted.try_error()->category == cue::ErrorCategory::WrongThread;
            secondRecorded.count_down();
        });
    std::jthread first([&]
        {
            secondRecorded.wait();
            std::string objectId = "new";
            recorded[0] = buffers[0].destroy_entity(old).has_value() &&
                          buffers[0].create_entity<WorldNumber, TransformComponent>(*scene.try_value(), objectId,
                                                                                     "New").has_value() &&
                          buffers[0].remove_component<WorldNumber>(keep).has_value();
            objectId = "discarded";
        });
    first.join();
    second.join();
    CUE_WORLD_CHECK(recorded[0] && recorded[1] && wrongThreadRejected);

    // 走査中にキューへ移しても、確定まで Entity の削除や Component 配列の変更は起こらない
    int seen = 0;
    const auto queried = world->for_each<const WorldNumber>(
        [&](EntityHandle a_entity, const WorldNumber &a_number) -> Result<void>
        {
            ++seen;
            if (a_entity == old)
            {
                auto submitted = world->defer_commands(buffers);
                if (!submitted.has_value())
                {
                    return submitted;
                }
            }
            else if (a_entity != keep || a_number.value != 9)
            {
                return Result<void>::failure({cue::ErrorCategory::Fatal, "Fixture.command_borrow"});
            }
            return Result<void>::success();
        });
    CUE_WORLD_CHECK(queried.has_value() && seen == 2 && world->find_by_id(*scene.try_value(), "old").has_value());
    // 消費後の再提出では同じコマンドを実行しない
    CUE_WORLD_CHECK(world->defer_commands(buffers).has_value());
    CUE_WORLD_CHECK(world->update(1ms).has_value());

    const auto spawned = world->find_by_id(*scene.try_value(), "new");
    CUE_WORLD_CHECK(spawned.has_value() && spawned.try_value()->index == old.index &&
                    spawned.try_value()->generation != old.generation);
    CUE_WORLD_CHECK(world->get_component<WorldNumber>(*spawned.try_value()).has_value() &&
                    world->get_component<TransformComponent>(*spawned.try_value()).has_value() &&
                    !world->get_component<WorldTag>(*spawned.try_value()).has_value());
    const auto replaced = world->get_component<WorldNumber>(keep);
    CUE_WORLD_CHECK(replaced.has_value() && (*replaced.try_value())->value == 0);
    CUE_WORLD_CHECK(world->shutdown().has_value());
    return 0;
}

/// @brief 宣言外の生成を行わず、失敗後に未実行のコマンドとその所有値を解放する
int test_typed_command_failure()
{
    struct PendingProbe final
    {
        World &world;
        bool &reentryRejected;
        /// @brief 未実行の捕捉値を回収する間は停止処理の再入を拒否する
        ~PendingProbe()
        {
            const auto stopped = world.shutdown();
            reentryRejected = !stopped.has_value() && stopped.try_error()->operation == "World.shutdown.reentry";
        }
    };
    bool ranLater = false;
    bool queuedNested = false;
    bool sawUnchangedScene = false;
    bool reentryRejected = false;
    std::weak_ptr<PendingProbe> pending;
    auto created = World::create();
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    const auto scene = world->create_scene_instance("Commands");
    CUE_WORLD_CHECK(scene.has_value());
    const auto instance = *scene.try_value();

    auto update = [&](World &a_world, const WorldUpdateContext &) -> Result<void>
    {
        auto queued = a_world.defer(
            [&](World &a_deferred)
            {
                auto owned = std::make_shared<PendingProbe>(a_deferred, reentryRejected);
                pending = owned;
                auto nested = a_deferred.defer([&, owned = std::move(owned)](World &a_pendingWorld)
                    {
                        ranLater = &owned->world == &a_pendingWorld;
                        return Result<void>::success();
                    });
                queuedNested = nested.has_value();
                return nested;
            });
        if (!queued.has_value())
        {
            return queued;
        }
        WorldCommandBuffer commands;
        auto recorded = commands.create_entity<WorldNumber, TransformComponent>(instance, "forbidden", "Forbidden");
        if (!recorded.has_value())
        {
            return recorded;
        }
        auto submitted = a_world.defer_commands(commands);
        if (!submitted.has_value())
        {
            return submitted;
        }
        return a_world.defer([&](World &)
            {
                ranLater = true;
                return Result<void>::success();
            });
    };
    auto stop = [&](World &a_world)
    {
        const auto objects = a_world.entities(instance);
        sawUnchangedScene = objects.has_value() && objects.try_value()->empty();
        return Result<void>::success();
    };
    CUE_WORLD_CHECK(world->add_system(std::make_unique<CallbackSystem>(update, nullptr, stop, WorldSystemDesc{
        .access = WorldSystemAccess{.writes = WorldSystemAccess::types<WorldNumber>()}})).has_value());
    CUE_WORLD_CHECK(world->initialize().has_value());
    const auto result = world->update(1ms);
    CUE_WORLD_CHECK(!result.has_value() && result.try_error()->operation == "World.system_write_not_declared" &&
                    queuedNested && !ranLater && pending.expired() && reentryRejected);
    const auto stopped = world->shutdown();
    CUE_WORLD_CHECK(!stopped.has_value() && stopped.try_error()->operation == "World.system_write_not_declared" &&
                    sawUnchangedScene);
    return 0;
}
/// @brief 管理バッファの容量不足で Entity が公開されず、予算を空ければ同じ ID で再試行できることを確認する
int test_entity_storage_budget()
{
    constexpr std::size_t k_budget = 8192;
    auto allocator = cue::MemoryAllocator::create({k_budget});
    CUE_WORLD_CHECK(allocator.has_value());
    const auto *account = allocator.try_value()->get();
    auto created = World::create(allocator.take_value());
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    const auto scene = world->create_scene_instance("Budget");
    CUE_WORLD_CHECK(scene.has_value());
    const auto instance = *scene.try_value();
    const auto empty = account->statistics();
    // Short String Optimization の範囲外の名前も、Slot が移動した後に検索できることを確認する
    const std::string name(96, 'W');
    const auto first = world->create_entity(instance, "first", name);
    CUE_WORLD_CHECK(first.has_value());
    const auto initial = account->statistics();
    CUE_WORLD_CHECK(initial.allocationCount == empty.allocationCount + 2 && initial.allocatedBytes < k_budget);

    // 同じ予算を消費する一時 Buffer で、逆引き拡張の直後の Slot 確保を失敗させる
    const auto availableForIndex = sizeof(std::size_t) * 2;
    CUE_WORLD_CHECK(initial.allocatedBytes + availableForIndex < k_budget);
    auto blocker = account->allocate(k_budget - initial.allocatedBytes - availableForIndex);
    CUE_WORLD_CHECK(blocker.has_value());
    const auto rejected = world->create_entity(instance, "second", "Second");
    CUE_WORLD_CHECK(!rejected.has_value() && rejected.try_error()->operation == "World.create_entity.storage");
    const auto afterFailure = world->entities(instance);
    CUE_WORLD_CHECK(afterFailure.has_value() && afterFailure.try_value()->size() == 1 &&
                    afterFailure.try_value()->front() == *first.try_value());
    CUE_WORLD_CHECK(!world->find_by_id(instance, "second").has_value());

    blocker.try_value()->reset();
    const auto second = world->create_entity(instance, "second", "Second");
    CUE_WORLD_CHECK(second.has_value() && second.try_value()->index == first.try_value()->index + 1);
    const auto moved = world->find_by_name(instance, name);
    CUE_WORLD_CHECK(moved.has_value() && *moved.try_value() == *first.try_value());
    CUE_WORLD_CHECK(world->add_component<TransformComponent>(*second.try_value()).has_value());
    // Transform が MicroArray を使う比較構成だけ、World の予算に最初の Page が加わる
    constexpr auto k_transformAllocations = cue::ecs::UsesMicroArray<TransformComponent>::value ? 1u : 0u;
    CUE_WORLD_CHECK(account->statistics().allocationCount == empty.allocationCount + 2 + k_transformAllocations);
    CUE_WORLD_CHECK(world->initialize().has_value() && world->update(1ms).has_value());
    CUE_WORLD_CHECK(world->shutdown().has_value());
    CUE_WORLD_CHECK(account->statistics().allocatedBytes == 0 && account->statistics().allocationCount == 0);
    return 0;
}

/// @brief 遅延生成の確定が容量不足で失敗した場合に、停止まで未公開かつ全領域が返却されることを確認する
int test_deferred_entity_storage_budget()
{
    constexpr std::size_t k_budget = 4096;
    auto allocator = cue::MemoryAllocator::create({k_budget});
    CUE_WORLD_CHECK(allocator.has_value());
    const auto *account = allocator.try_value()->get();
    auto created = World::create(allocator.take_value());
    CUE_WORLD_CHECK(created.has_value());
    auto world = created.take_value();
    const auto scene = world->create_scene_instance("Deferred budget");
    CUE_WORLD_CHECK(scene.has_value());
    const auto instance = *scene.try_value();
    const auto used = account->statistics().allocatedBytes;
    CUE_WORLD_CHECK(used + sizeof(std::size_t) < k_budget);
    // 逆引き 1 要素分だけを残し、確定処理後は予算に空きがないまま停止する
    auto blocker = account->allocate(k_budget - used - sizeof(std::size_t));
    CUE_WORLD_CHECK(blocker.has_value());
    bool emptyOnStop = false;
    auto stop = [&](World &a_world)
    {
        const auto entities = a_world.entities(instance);
        emptyOnStop = entities.has_value() && entities.try_value()->empty();
        return Result<void>::success();
    };
    CUE_WORLD_CHECK(world->add_system(std::make_unique<CallbackSystem>(nullptr, nullptr, stop)).has_value());
    CUE_WORLD_CHECK(world->initialize().has_value());
    WorldCommandBuffer commands;
    CUE_WORLD_CHECK(commands.create_entity(instance, "deferred", "Object").has_value());
    CUE_WORLD_CHECK(world->defer_commands(commands).has_value());
    const auto failed = world->update(1ms);
    CUE_WORLD_CHECK(!failed.has_value() && failed.try_error()->operation == "World.create_entity.storage");
    CUE_WORLD_CHECK(account->statistics().allocatedBytes == k_budget);
    CUE_WORLD_CHECK(!world->update(1ms).has_value());
    const auto stopped = world->shutdown();
    CUE_WORLD_CHECK(!stopped.has_value() && stopped.try_error()->operation == "World.create_entity.storage" &&
                    emptyOnStop);
    CUE_WORLD_CHECK(account->statistics().allocatedBytes == blocker.try_value()->size());
    blocker.try_value()->reset();
    CUE_WORLD_CHECK(account->statistics().allocatedBytes == 0 && account->statistics().allocationCount == 0);
    return 0;
}
#undef CUE_WORLD_CHECK
} // namespace

/// @brief World の所有・Instance・世代・遅延更新・失敗回収を検証する
int main()
{
    const std::array tests{test_instances_and_handles,     test_transform_and_systems,         test_system_order,
                           test_deferred_mutations,        test_multi_and_instance_retirement, test_failure_cleanup,
                           test_thread_and_deferred_limit, test_failed_world_shutdown_query, test_sparse_query,
                           test_system_access_and_schedule, test_invalid_system_schedule, test_typed_commands,
                           test_typed_command_failure, test_entity_storage_budget, test_deferred_entity_storage_budget};
    for (const auto test : tests)
    {
        try
        {
            if (test() != 0)
                return 1;
        }
        catch (const std::exception &error)
        {
            std::fprintf(stderr, "World test exception: %s\n", error.what());
            return 1;
        }
    }
    return 0;
}

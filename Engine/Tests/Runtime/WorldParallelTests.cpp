#include <Runtime/World.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <Jobs/JobSystem.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <SceneRuntime/RenderSceneExtraction.h>

namespace
{
using namespace std::chrono_literals;
using cue::EntityHandle;
using cue::JobSystem;
using cue::Result;
using cue::TransformComponent;
using cue::World;
using cue::WorldCommandBuffer;
using cue::WorldSystemDesc;
using cue::WorldUpdateContext;

#define CHECK(...)                                                                                                    \
    do                                                                                                                \
    {                                                                                                                 \
        if (!(__VA_ARGS__))                                                                                           \
        {                                                                                                             \
            std::fprintf(stderr, "WorldParallelTests:%d: %s\n", __LINE__, #__VA_ARGS__);                               \
            return false;                                                                                             \
        }                                                                                                             \
    } while (false)

/// @brief Test 用の型付き Query と観測用 Callback を登録する
template <cue::WorldComponent... T> class CallbackQuery final : public cue::WorldQuerySystem<T...>
{
    using callback = std::function<Result<void>(EntityHandle, const WorldUpdateContext &, WorldCommandBuffer &, T &...)>;

  public:
    /// @brief Callback を所有し、World の通常の登録経路を使う
    CallbackQuery(WorldSystemDesc a_desc, callback a_run, std::function<Result<void>(World &)> a_stop = {})
        : cue::WorldQuerySystem<T...>(std::move(a_desc)), m_run(std::move(a_run)), m_stop(std::move(a_stop))
    {
    }

  private:
    /// @brief 失敗した Tick の確定結果を Owner の停止処理で観測する
    Result<void> shutdown(World &a_world) override
    {
        return m_stop ? m_stop(a_world) : Result<void>::success();
    }

    /// @brief この範囲の借用値だけで Test の検証を行う
    Result<void> update_entity(EntityHandle a_entity, const WorldUpdateContext &a_context,
                               WorldCommandBuffer &a_commands, T &...a_values) const override
    {
        return m_run(a_entity, a_context, a_commands, a_values...);
    }

    callback m_run;
    std::function<Result<void>(World &)> m_stop;
};

/// @brief Worker が同時に到達したことを、失敗時にも時間を区切って検証する
class Rendezvous final
{
  public:
    /// @brief 2 Job の処理が重なった場合だけ成功する
    [[nodiscard]] bool meet()
    {
        std::unique_lock lock(m_mutex);
        ++m_arrivals;
        m_changed.notify_all();
        return m_changed.wait_for(lock, 3s, [&] { return m_arrivals == 2; });
    }

  private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    int m_arrivals = 0;
};

struct Frame final
{
    cue::SceneRenderSnapshot snapshot;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> spawned;
};

/// @brief 同じ Scene を 1 Tick 更新し、行列と型付きコマンドの確定結果を所有値で返す
bool run_scene(JobSystem *a_jobs, Frame &a_frame)
{
    using cue::MeshRendererComponent;
    constexpr std::uint32_t k_count = 192;
    const auto owner = std::this_thread::get_id();
    std::atomic_bool ranOnWorker = false;
    auto created = World::create();
    CHECK(created.has_value());
    auto &world = **created.try_value();
    const auto scene = world.create_scene_instance("Scene");
    CHECK(scene.has_value());
    const auto instance = *scene.try_value();
    const auto camera = world.create_entity(instance, "Camera", "Camera");
    CHECK(camera.has_value() && world.add_component<cue::CameraComponent>(*camera.try_value()).has_value() &&
          world.add_component<TransformComponent>(*camera.try_value()).has_value());
    for (std::uint32_t index = 1; index <= k_count; ++index)
    {
        const auto entity = world.create_entity(instance, std::to_string(index), "Mesh");
        CHECK(entity.has_value() && world.add_component<TransformComponent>(*entity.try_value()).has_value());
        const auto mesh = world.add_component<MeshRendererComponent>(*entity.try_value());
        CHECK(mesh.has_value());
        (*mesh.try_value())->set_active(index % 16 != 0);
    }
    using MovingQuery = CallbackQuery<TransformComponent, const MeshRendererComponent>;
    auto motion = std::make_unique<MovingQuery>(WorldSystemDesc{
        .access = cue::WorldSystemAccess{.writes = cue::WorldSystemAccess::types<MeshRendererComponent>()}},
        [&](EntityHandle a_entity, const WorldUpdateContext &a_context, WorldCommandBuffer &a_commands,
            TransformComponent &a_transform, const MeshRendererComponent &) -> Result<void>
        {
            if (std::this_thread::get_id() != owner)
            {
                ranOnWorker = true;
            }
            auto local = a_transform.local();
            local.position.x = static_cast<float>(a_entity.index + a_context.tick);
            auto moved = a_transform.set_local(local);
            if (!moved.has_value() || a_entity.index % 63 != 1)
            {
                return moved;
            }
            // 別の範囲からの生成も Slot の再利用順に影響するため、直列と同じ結果を照合する
            auto destroyed = a_commands.destroy_entity(a_entity);
            if (!destroyed.has_value())
            {
                return destroyed;
            }
            return a_commands.create_entity<TransformComponent, MeshRendererComponent>(
                instance, "New" + std::to_string(a_entity.index), "Spawned");
        });
    CHECK(world.add_system(std::move(motion)).has_value() && world.initialize().has_value());
    auto updated = a_jobs ? world.update(1ms, *a_jobs) : world.update(1ms);
    if (const auto *error = updated.try_error())
    {
        std::fprintf(stderr, "run_scene: %s\n", error->operation.c_str());
    }
    CHECK(updated.has_value() && ranOnWorker == (a_jobs && a_jobs->worker_count() != 0));

    auto snapshot = cue::extract_render_scene(world);
    CHECK(snapshot.has_value() && snapshot.try_value()->camera && snapshot.try_value()->objects.size() == 180);
    a_frame.snapshot = snapshot.take_value();
    for (std::uint32_t index = 1; index <= k_count; index += 63)
    {
        if (index % 16 != 0)
        {
            const auto entity = world.find_by_id(instance, "New" + std::to_string(index));
            CHECK(entity.has_value() && entity.try_value()->index == index && entity.try_value()->generation == 2);
            a_frame.spawned.emplace_back(entity.try_value()->index, entity.try_value()->generation);
        }
    }
    CHECK(world.shutdown().has_value());
    return true;
}

/// @brief Snapshot の Camera、Mesh の順序と値、構造変更後の Handle が各経路で一致することを確かめる
bool compare_scenes(cue::WindowsThreadServices &a_services, JobSystem &a_parallel)
{
    auto limited = JobSystem::create({2, 1}, *a_services.threadFactory, *a_services.waiter);
    // Waiter は JobSystem 専用なので、比較用 Pool ごとに別の待機点を利用する
    CHECK(limited.has_value());
    Frame serial;
    Frame parallel;
    Frame constrained;
    Frame fallback;
    CHECK(run_scene(nullptr, serial) && run_scene(&a_parallel, parallel) &&
          run_scene(limited.try_value()->get(), constrained));
    CHECK((*limited.try_value())->shutdown().has_value());
    auto inlineJobs = JobSystem::create({0}, *a_services.threadFactory, *a_services.waiter);
    CHECK(inlineJobs.has_value() && run_scene(inlineJobs.try_value()->get(), fallback));
    auto idleWorld = World::create();
    CHECK(idleWorld.has_value() && (*idleWorld.try_value())->initialize().has_value());
    const auto attempted = (*inlineJobs.try_value())->submit([&](std::stop_token) -> Result<void>
        {
            // 0 Worker の Job は Owner 上で動くため Thread の照合だけでは再入を防げない
            const auto update = (*idleWorld.try_value())->update(1ms, **inlineJobs.try_value());
            return !update.has_value() && update.try_error()->operation == "World.update.job_reentry" ?
                       Result<void>::success() :
                       Result<void>::failure({cue::ErrorCategory::InvalidState, "Fixture.job_reentry"});
        });
    CHECK(attempted.has_value() && (*inlineJobs.try_value())->wait(*attempted.try_value()).has_value() &&
          (*idleWorld.try_value())->shutdown().has_value() && (*inlineJobs.try_value())->shutdown().has_value());
    for (const auto *other : {&parallel, &constrained, &fallback})
    {
        CHECK(other->snapshot.camera->view == serial.snapshot.camera->view && other->spawned == serial.spawned);
        for (std::size_t index = 0; index < serial.snapshot.objects.size(); ++index)
        {
            const auto &expected = serial.snapshot.objects[index];
            const auto &actual = other->snapshot.objects[index];
            CHECK(actual.world == expected.world && actual.meshId == expected.meshId &&
                  actual.materialId == expected.materialId && actual.textureOverride == expected.textureOverride);
        }
    }
    return true;
}

struct Shared final : cue::ecs::IComponentTag
{
};
struct First final : cue::ecs::IComponentTag
{
    int value = 0;
};
struct Second final : cue::ecs::IComponentTag
{
    int value = 0;
};

/// @brief 共有読み取りと別々の書き込みを同時実行し、同一 Component の書き込みを後続へ分離する
bool verify_system_groups(JobSystem &a_jobs)
{
    Rendezvous rendezvous;
    std::atomic_uint finished = 0;
    std::atomic_bool conflictFinished = false;
    auto created = World::create();
    CHECK(created.has_value());
    auto &world = **created.try_value();
    const auto instance = world.create_scene_instance("Systems");
    CHECK(instance.has_value());
    const auto entity = world.create_entity(*instance.try_value(), "Object", "Object");
    CHECK(entity.has_value() && world.add_component<Shared>(*entity.try_value()).has_value() &&
          world.add_component<First>(*entity.try_value()).has_value() &&
          world.add_component<Second>(*entity.try_value()).has_value());

    const auto update = [&](EntityHandle, const WorldUpdateContext &, WorldCommandBuffer &a_commands,
                            const Shared &, auto &a_out) -> Result<void>
    {
        if (!rendezvous.meet())
        {
            return Result<void>::failure({cue::ErrorCategory::InvalidState, "Fixture.systems_not_parallel"});
        }
        a_out.value = 1;
        ++finished;
        const char *name = std::is_same_v<std::remove_reference_t<decltype(a_out)>, First> ? "Left" : "Right";
        return a_commands.create_entity(*instance.try_value(), name, name);
    };
    CHECK(world.add_system(std::make_unique<CallbackQuery<const Shared, First>>(WorldSystemDesc{}, update)).has_value());
    CHECK(world.add_system(std::make_unique<CallbackQuery<const Shared, Second>>(WorldSystemDesc{}, update)).has_value());
    CHECK(world.add_system(std::make_unique<CallbackQuery<Shared>>(WorldSystemDesc{.id = "conflict"},
        [&](EntityHandle, const WorldUpdateContext &, WorldCommandBuffer &, Shared &) -> Result<void>
        {
            if (finished != 2)
            {
                return Result<void>::failure({cue::ErrorCategory::InvalidState, "Fixture.system_conflict"});
            }
            // 独立 Component の後続 System が依存を無視して走ると、完了前であることを観測できる
            std::this_thread::sleep_for(20ms);
            conflictFinished = true;
            return Result<void>::success();
        })).has_value());
    CHECK(world.add_system(std::make_unique<CallbackQuery<const First>>(WorldSystemDesc{.after = {"conflict"}},
        [&](EntityHandle, const WorldUpdateContext &, WorldCommandBuffer &, const First &) -> Result<void>
        {
            return conflictFinished ? Result<void>::success() :
                       Result<void>::failure({cue::ErrorCategory::InvalidState, "Fixture.system_dependency"});
        })).has_value());
    CHECK(world.initialize().has_value() && world.update(1ms, a_jobs).has_value());
    const auto left = world.get_component<const First>(*entity.try_value());
    const auto right = world.get_component<const Second>(*entity.try_value());
    CHECK(left.has_value() && right.has_value() && (*left.try_value())->value == 1 && (*right.try_value())->value == 1);
    const auto leftBorn = world.find_by_id(*instance.try_value(), "Left");
    const auto rightBorn = world.find_by_id(*instance.try_value(), "Right");
    CHECK(leftBorn.has_value() && rightBorn.has_value() && leftBorn.try_value()->index == 1 &&
          rightBorn.try_value()->index == 2);
    CHECK(world.shutdown().has_value());
    return true;
}

/// @brief 同一 Query の範囲が重なって動くことと、片方が失敗しても全範囲を回収することを検証する
bool verify_failed_range(cue::WindowsThreadServices &a_services)
{
    auto jobs = JobSystem::create({2}, *a_services.threadFactory, *a_services.waiter);
    CHECK(jobs.has_value());
    Rendezvous rendezvous;
    std::atomic_bool laterFinished = false;
    bool commandsDiscarded = false;
    auto created = World::create();
    CHECK(created.has_value());
    auto &world = **created.try_value();
    const auto scene = world.create_scene_instance("Ranges");
    CHECK(scene.has_value());
    for (std::uint32_t index = 0; index < 128; ++index)
    {
        const auto entity = world.create_entity(*scene.try_value(), std::to_string(index), "Range Item");
        CHECK(entity.has_value() && world.add_component<First>(*entity.try_value()).has_value());
    }
    CHECK(world.add_system(std::make_unique<CallbackQuery<First>>(WorldSystemDesc{},
        [&](EntityHandle a_entity, const WorldUpdateContext &, WorldCommandBuffer &a_commands, First &) -> Result<void>
        {
            if (a_entity.index == 0 || a_entity.index == 64)
            {
                if (!rendezvous.meet())
                {
                    return Result<void>::failure({cue::ErrorCategory::InvalidState, "Fixture.ranges_not_parallel"});
                }
                if (a_entity.index == 0)
                {
                    return Result<void>::failure({cue::ErrorCategory::InvalidArgument, "Fixture.range_failed"});
                }
                std::this_thread::sleep_for(20ms);
                const auto ownerOnly = world.is_alive(a_entity);
                if (ownerOnly.has_value() || ownerOnly.try_error()->category != cue::ErrorCategory::WrongThread)
                {
                    return Result<void>::failure({cue::ErrorCategory::InvalidState, "Fixture.worker_world_access"});
                }
                return a_commands.create_entity(*scene.try_value(), "Reserved", "Reserved");
            }
            if (a_entity.index == 127)
            {
                laterFinished = true;
            }
            return Result<void>::success();
        },
        [&](World &a_world)
        {
            const auto reserved = a_world.find_by_id(*scene.try_value(), "Reserved");
            commandsDiscarded = !reserved.has_value() && reserved.try_error()->operation == "World.find.not_found";
            return Result<void>::success();
        })).has_value());
    CHECK(world.initialize().has_value());
    const auto failed = world.update(1ms, **jobs.try_value());
    CHECK(!failed.has_value() && failed.try_error()->operation == "Fixture.range_failed" && laterFinished);
    const auto stopped = world.shutdown();
    CHECK(!stopped.has_value() && stopped.try_error()->operation == "Fixture.range_failed" && commandsDiscarded);
    CHECK((*jobs.try_value())->shutdown().has_value());
    return true;
}
#undef CHECK
} // namespace

/// @brief 別々の Waiter を使って実 Worker の ECS 更新を検証する
int main()
{
    auto services = cue::create_windows_thread_services();
    auto limitedServices = cue::create_windows_thread_services();
    if (!services.has_value() || !limitedServices.has_value())
    {
        return 1;
    }
    auto &poolServices = *services.try_value();
    auto jobs = JobSystem::create({4}, *poolServices.threadFactory, *poolServices.waiter);
    if (!jobs.has_value())
    {
        return 1;
    }
    auto &pool = **jobs.try_value();
    const bool compared = compare_scenes(*limitedServices.try_value(), pool);
    const bool grouped = compared && verify_system_groups(pool);
    const auto stopped = pool.shutdown();
    return grouped && stopped.has_value() && verify_failed_range(poolServices) ? 0 : 1;
}

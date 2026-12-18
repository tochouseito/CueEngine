#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(CUE_ECS_BENCH_TRACY)
#include <tracy/Tracy.hpp>
#endif

#include <Assets/BuiltinMesh.h>
#include <Jobs/JobSystem.h>
#include <Math/Transform.h>
#include <Memory/PagePool.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Profiler/Profiler.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <SceneRuntime/RenderSceneExtraction.h>

namespace cue::detail
{
/// @brief 計測専用。通常の Query と選別・Callback の実装を共有する全 Slot 走査と、実際の候補数を取得する
struct WorldQueryTimingAccess final
{
    template <WorldComponent... T, typename F>
    [[nodiscard]] static Result<void> scan_slots(World &a_world, F &&a_callback)
    {
        return a_world.for_each_impl<false, T...>(std::forward<F>(a_callback));
    }

    /// @brief 計測外で索引の候補を作り、密な場合の全 Slot フォールバックも件数に反映する
    template <WorldComponent... T>
    [[nodiscard]] static std::size_t candidate_count(const World &a_world, bool a_indexed = true)
    {
        if (!a_indexed)
        {
            return a_world.m_entityStorage->slots.size();
        }
        ecs::Archetype required;
        (required.set(ecs::ComponentID<std::remove_const_t<T>>()), ...);
        const auto slots = a_world.query_slots(required);
        return slots ? slots->size() : a_world.m_entityStorage->slots.size();
    }
};
} // namespace cue::detail

namespace
{
using clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr std::uint32_t k_seed = 188;
constexpr int k_warmup = 30;
constexpr int k_samples = 120;
constexpr std::size_t k_pageValues = 1024;
constexpr std::uint32_t k_layoutValues = 1024 * 1024 + 31;

struct Scenario final
{
    std::uint32_t entities;
    std::uint32_t matches;
};

struct Selection final : cue::ecs::IComponentTag
{
    std::uint32_t salt = 0;
};

template <int Channel> struct State final : cue::ecs::IComponentTag
{
    std::uint32_t value = 0;
};

} // namespace

#if !defined(CUE_ECS_BENCH_VECTOR)
namespace cue::ecs
{
/// @brief 実 ECS のページ格納へ接続する。Vector 版は同じ型・配置と処理を従来の格納で測る
template <int Channel> struct UsesMicroArray<State<Channel>> : std::true_type
{
};

template <> struct UsesMicroArray<Selection> : std::true_type
{
};
} // namespace cue::ecs
#endif

namespace
{
#if defined(CUE_ECS_BENCH_VECTOR)
constexpr char k_ecsStorage[] = "Vector";
#else
constexpr char k_ecsStorage[] = "MicroArray";
#endif

/// @brief 整数演算だけで、各 Worker と反復の結果を厳密比較できる更新を行う
std::uint32_t advance(std::uint32_t a_value, std::uint32_t a_salt) noexcept
{
    for (int round = 0; round < 8; ++round)
    {
        a_value = std::rotl(a_value + a_salt, 5) ^ 0x9e3779b9u;
    }
    return a_value;
}

template <int Channel> class UpdateSystem final : public cue::WorldQuerySystem<State<Channel>, const Selection>
{
  public:
    /// @brief 2 System が Selection の読み取りを共有し、別々の Component へ書く
    UpdateSystem() = default;

  private:
    /// @brief 自身が借りた Component だけを更新する
    cue::Result<void> update_entity(cue::EntityHandle, const cue::WorldUpdateContext &, cue::WorldCommandBuffer &,
                                    State<Channel> &a_state, const Selection &a_selection) const override
    {
        a_state.value = advance(a_state.value, a_selection.salt);
        return cue::Result<void>::success();
    }
};

/// @brief 失敗した計測を CSV に混ぜず、原因を保持して中断する
template <typename T> T require(cue::Result<T> a_result)
{
    if (const auto *error = a_result.try_error())
    {
        throw std::runtime_error(error->operation);
    }
    return a_result.take_value();
}

/// @brief 値を持たない Result の失敗も同じ境界へ伝える
void require(const cue::Result<void> &a_result)
{
    if (const auto *error = a_result.try_error())
    {
        throw std::runtime_error(error->operation);
    }
}

struct Fixture final
{
    std::unique_ptr<cue::World> world;
    std::vector<cue::EntityHandle> handles;
    std::vector<std::uint32_t> salts;
};

/// @brief 数と Seed から厳密な密度を再現し、World の Slot 順に対象を分散させる
Fixture make_fixture(Scenario a_case)
{
    Fixture fixture{.world = require(cue::World::create())};
    auto &world = *fixture.world;
    const auto scene = require(world.create_scene_instance("EcsBenchmark"));
    fixture.handles.reserve(a_case.entities);
    fixture.salts.resize(a_case.entities);
    std::vector<std::uint32_t> order(a_case.entities);
    std::iota(order.begin(), order.end(), 0u);
    std::mt19937 random(k_seed);
    std::ranges::shuffle(order, random);
    for (const auto index : std::span(order).first(a_case.matches))
    {
        fixture.salts[index] = static_cast<std::uint32_t>(random()) | 1u;
    }
    for (std::uint32_t index = 0; index < a_case.entities; ++index)
    {
        const auto entity = require(world.create_entity(scene, std::to_string(index), "Probe"));
        fixture.handles.push_back(entity);
        require(world.add_component<State<0>>(entity))->value = index;
        require(world.add_component<State<1>>(entity))->value = index ^ 0xffu;
        if (const auto salt = fixture.salts[index])
        {
            require(world.add_component<Selection>(entity))->salt = salt;
        }
    }
    require(world.add_system(std::make_unique<UpdateSystem<0>>()));
    require(world.add_system(std::make_unique<UpdateSystem<1>>()));
    require(world.initialize());
    return fixture;
}

/// @brief 正常な比較では計測中にログを出さず、既存 Profiler へ終了時刻との差だけを渡す
template <typename Operation, typename AfterSample = std::nullptr_t>
void measure(bool a_tracy, const char *a_name, Scenario a_case, std::uint32_t a_workers, std::size_t a_candidates,
             std::size_t a_callbacks, Operation &&a_run, const char *a_storage = k_ecsStorage,
             AfterSample a_afterSample = nullptr)
{
    cue::Profiler profiler;
    const auto metric = profiler.create_metric(a_name);
#if defined(CUE_ECS_BENCH_TRACY)
    const auto traceName = a_workers ? std::string(a_name) + "." + std::to_string(a_workers) : std::string(a_name);
#endif
    for (int index = -k_warmup; index < k_samples; ++index)
    {
        const auto elapsed = [&]()
        {
#if defined(CUE_ECS_BENCH_TRACY)
            if (a_tracy && index >= 0)
            {
                // CSV Export が読む Source Location に方式名を持たせる
                ZoneTransientN(zone, traceName.c_str(), true);
                const auto begin = clock::now();
                a_run();
                return clock::now() - begin;
            }
#endif
            const auto begin = clock::now();
            a_run();
            return clock::now() - begin;
        }();
        if (index >= 0)
        {
            metric.add(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed));
        }
        if constexpr (!std::is_same_v<AfterSample, std::nullptr_t>)
        {
            a_afterSample(index);
        }
    }
    const auto stats = metric.statistics();
    std::printf("%s,%s,%s,%u,%u,%u,%zu,%zu,%zu,%lld,%lld,%lld\n", CUE_ECS_BENCH_CONFIG, a_storage, a_name,
                a_case.entities, a_case.matches, a_workers, a_candidates, a_callbacks, stats.sampleCount,
                static_cast<long long>(stats.averageDuration.count()),
                static_cast<long long>(stats.p95Duration.count()), static_cast<long long>(stats.maxDuration.count()));
}

/// @brief 候補の収集から Callback までを測り、走査順と訪問集合が同じことを全反復で照合する
void measure_query(bool a_tracy, Scenario a_case, const Fixture &a_fixture)
{
    auto &world = *a_fixture.world;
    using access = cue::detail::WorldQueryTimingAccess;
    std::uint64_t expectedHash = 0;
    for (std::size_t index = 0; index < a_fixture.handles.size(); ++index)
    {
        if (a_fixture.salts[index] != 0)
        {
            expectedHash = expectedHash * 16777619u + a_fixture.handles[index].index + a_fixture.salts[index] + index;
        }
    }
    const auto run = [&](bool a_indexed)
    {
        std::uint64_t hash = 0;
        std::uint32_t count = 0;
        const auto visit = [&](cue::EntityHandle a_entity, const State<0> &a_state, const Selection &a_selection)
        {
            ++count;
            hash = hash * 16777619u + a_entity.index + a_selection.salt + a_state.value;
            return cue::Result<void>::success();
        };
        require(a_indexed ? world.for_each<const State<0>, const Selection>(visit)
                          : access::scan_slots<const State<0>, const Selection>(world, visit));
        if (hash != expectedHash || count != a_case.matches)
        {
            throw std::runtime_error("Query callback count or order mismatch");
        }
    };
    const auto fullSlots = access::candidate_count<const State<0>, const Selection>(world, false);
    const auto candidates = access::candidate_count<const State<0>, const Selection>(world);
    measure(a_tracy, "Query.FullSlots", a_case, 0, fullSlots, a_case.matches, [&] { run(false); });
    measure(a_tracy, "Query.Indexed", a_case, 0, candidates, a_case.matches, [&] { run(true); });
}

using updateValues = std::vector<std::array<std::uint32_t, 2>>;

/// @brief World の更新結果を回収し、次の方式を同じ配置と初期値から始められるようにする
updateValues measure_update(bool a_tracy, Scenario a_case, const Fixture &a_fixture, cue::JobSystem *a_jobs)
{
    auto &world = *a_fixture.world;
    const auto candidates =
        cue::detail::WorldQueryTimingAccess::candidate_count<const State<0>, const Selection>(world);
    const auto workers = a_jobs ? a_jobs->worker_count() : 0u;
    measure(a_tracy, workers ? "Update.Jobs" : "Update.Serial", a_case, workers, candidates * 2,
            static_cast<std::size_t>(a_case.matches) * 2,
            [&]
            {
                require(a_jobs ? world.update(16ms, *a_jobs) : world.update(16ms));
            });
    updateValues values;
    values.reserve(a_fixture.handles.size());
    for (std::size_t index = 0; index < a_fixture.handles.size(); ++index)
    {
        const auto entity = a_fixture.handles[index];
        auto &first = require(world.get_component<State<0>>(entity))->value;
        auto &second = require(world.get_component<State<1>>(entity))->value;
        values.push_back({first, second});
        const std::array initial{static_cast<std::uint32_t>(index), static_cast<std::uint32_t>(index) ^ 0xffu};
        auto expected = initial;
        if (const auto salt = a_fixture.salts[index])
        {
            for (int tick = 0; tick < k_samples + k_warmup; ++tick)
            {
                for (auto &value : expected)
                {
                    value = advance(value, salt);
                }
            }
        }
        if (values.back() != expected)
        {
            throw std::runtime_error("Unexpected World update result");
        }
        first = initial[0];
        second = initial[1];
    }
    return values;
}

/// @brief 連続配列と Page 内で更新内容を共有し、配置だけの違いを測る
void update_values(std::span<std::uint32_t> a_values) noexcept
{
    for (auto &value : a_values)
    {
        value = advance(value, k_seed);
    }
}

struct ValuePage final
{
    cue::PageLease lease;
    std::span<std::uint32_t> values;
};

/// @brief 現行の単一連続配列と、同じ順序の固定容量 Page を使った試作を比較する
void measure_layout(bool a_tracy)
{
    using pageArray = std::array<std::uint32_t, k_pageValues>;
    const auto pageCount = (k_layoutValues + k_pageValues - 1) / k_pageValues;
    const auto allocator = require(cue::MemoryAllocator::create());
    const auto pool = require(cue::PagePool::create(*allocator, {sizeof(pageArray), alignof(pageArray), pageCount, 0}));
    std::vector<ValuePage> pages;
    pages.reserve(pageCount);
    std::mt19937 random(k_seed);
    std::vector<std::uint32_t> dense(k_layoutValues);
    std::ranges::generate(dense, [&] { return static_cast<std::uint32_t>(random()); });
    auto remaining = std::span<const std::uint32_t>(dense);
    while (!remaining.empty())
    {
        auto lease = require(pool->acquire());
        // Page の所有権を保持したまま明示的に配列を構築し、末尾 Page は使用範囲だけを更新する
        auto *storage = std::construct_at(reinterpret_cast<pageArray *>(lease.bytes().data()));
        auto used = std::span(*storage).first((std::min)(remaining.size(), k_pageValues));
        std::ranges::copy(remaining.first(used.size()), used.begin());
        remaining = remaining.subspan(used.size());
        pages.push_back({std::move(lease), used});
    }
    const Scenario sizes{k_layoutValues, k_layoutValues};
    measure(a_tracy, "Layout.Contiguous", sizes, 0, k_layoutValues, k_layoutValues, [&] { update_values(dense); });
    measure(a_tracy, "Layout.PagedPrototype", sizes, 0, k_layoutValues, k_layoutValues,
            [&]
            {
                for (auto &page : pages)
                {
                    update_values(page.values);
                }
            });
    remaining = dense;
    for (const auto &page : pages)
    {
        if (!std::ranges::equal(page.values, remaining.first(page.values.size())))
        {
            throw std::runtime_error("Paged layout differs from contiguous layout");
        }
        remaining = remaining.subspan(page.values.size());
    }
}

class MoveMeshes final : public cue::WorldQuerySystem<cue::TransformComponent, const cue::MeshRendererComponent>
{
  public:
    /// @brief 描画対象の Transform を、World の通常の System 経路で更新する
    MoveMeshes() = default;

  private:
    /// @brief 位置を更新する。姿勢行列の検証・同期は Engine の通常の経路を通る
    cue::Result<void> update_entity(cue::EntityHandle, const cue::WorldUpdateContext &a_context,
                                    cue::WorldCommandBuffer &, cue::TransformComponent &a_transform,
                                    const cue::MeshRendererComponent &) const override
    {
        auto local = a_transform.local();
        local.position.x += std::chrono::duration<float, std::milli>(a_context.deltaTime).count() / 16.0f;
        return a_transform.set_local(local);
    }
};

/// @brief 実 World の更新と描画用 Snapshot 抽出を分けて計時し、出力の順序と行列を照合する
void measure_transform_scene(bool a_tracy, Scenario a_case, cue::JobSystem &a_jobs)
{
    constexpr const char *k_storage = cue::ecs::UsesMicroArray<cue::TransformComponent>::value ? "MicroArray" : "Vector";
    auto world = require(cue::World::create());
    const auto scene = require(world->create_scene_instance("TransformBenchmark"));
    const auto camera = require(world->create_entity(scene, "Camera", "Camera"));
    require(world->add_component<cue::TransformComponent>(camera));
    require(world->add_component<cue::CameraComponent>(camera));

    // 同じ密度と Slot 順を両構成で再現する。Mesh のない Entity も Transform の同期対象に含まれる
    std::vector<std::uint32_t> order(a_case.entities);
    std::iota(order.begin(), order.end(), 0u);
    std::mt19937 random(k_seed);
    std::ranges::shuffle(order, random);
    std::vector<bool> rendered(a_case.entities, false);
    for (const auto index : std::span(order).first(a_case.matches))
    {
        rendered[index] = true;
    }
    std::vector<cue::EntityHandle> handles;
    handles.reserve(a_case.entities);
    for (std::uint32_t index = 0; index < a_case.entities; ++index)
    {
        const auto entity = require(world->create_entity(scene, std::to_string(index), "Object"));
        handles.push_back(entity);
        auto *transform = require(world->add_component<cue::TransformComponent>(entity));
        cue::math::floatTransform local;
        local.position.x = static_cast<float>(index);
        require(transform->set_local(local));
        if (rendered[index])
        {
            require(world->add_component<cue::MeshRendererComponent>(entity));
        }
    }
    require(world->add_system(std::make_unique<MoveMeshes>()));
    require(world->initialize());

    using access = cue::detail::WorldQueryTimingAccess;
    const auto candidates = access::candidate_count<cue::TransformComponent, const cue::MeshRendererComponent>(*world);
    const auto cameraCandidates = access::candidate_count<cue::TransformComponent, cue::CameraComponent>(*world);

    const std::array<cue::JobSystem *, 2> jobModes{nullptr, &a_jobs};
    for (auto *jobs : jobModes)
    {
        const auto workers = jobs ? jobs->worker_count() : 0u;
        measure(a_tracy, "Render.TransformUpdate", a_case, workers, candidates, a_case.matches,
                [&] { require(jobs ? world->update(16ms, *jobs) : world->update(16ms)); }, k_storage);

        // Snapshot の返却は計時外で行い、最後の所有値だけを照合用に残す
        std::optional<cue::SceneRenderSnapshot> snapshot;
        measure(a_tracy, "Render.Snapshot", a_case, workers, candidates + cameraCandidates, a_case.matches + 1u,
                [&] { snapshot.emplace(require(cue::extract_render_scene(*world))); }, k_storage,
                [&](int a_index)
                {
                    if (a_index != k_samples - 1)
                    {
                        snapshot.reset();
                    }
                });
        if (!snapshot->camera || snapshot->objects.size() != a_case.matches)
        {
            throw std::runtime_error("Unexpected camera or object count in render snapshot");
        }
        std::size_t objectIndex = 0;
        for (std::size_t index = 0; index < handles.size(); ++index)
        {
            if (!rendered[index])
            {
                continue;
            }
            const auto &object = snapshot->objects[objectIndex++];
            cue::math::floatTransform expected;
            expected.position.x = static_cast<float>(index + k_warmup + k_samples);
            if (object.world != require(expected.to_matrix()) || object.meshId != cue::k_cubeMeshId)
            {
                throw std::runtime_error("Unexpected object order or transform in render snapshot");
            }
            // 次の方式は同じ座標から Warmup を始める
            expected.position.x = static_cast<float>(index);
            require(require(world->get_component<cue::TransformComponent>(handles[index]))->set_local(expected));
        }
    }
    require(world->shutdown());
}

/// @brief 明示した詳細計測だけで Capture を待ち、接続できなければ比較を中断する
void wait_for_tracy()
{
#if defined(CUE_ECS_BENCH_TRACY)
    std::fputs("READY\n", stderr);
    const auto deadline = clock::now() + 25s;
    while (!TracyIsConnected && clock::now() < deadline)
    {
        std::this_thread::sleep_for(5ms);
    }
    if (TracyIsConnected)
    {
        return;
    }
#endif
    throw std::runtime_error("TracyX capture did not connect (requires TracyX Debug/Development build)");
}
} // namespace

/// @brief 同一マシン上で Query、Worker 数、メモリ配置を独立に調べる
int main(int a_count, char **a_arguments)
{
    bool capture = false;
    bool transform = false;
    for (int index = 1; index < a_count; ++index)
    {
        const std::string_view option(a_arguments[index]);
        if (option == "--tracy" && !capture)
        {
            capture = true;
        }
        else if (option == "--transform" && !transform)
        {
            transform = true;
        }
        else
        {
            std::fputs("Usage: CueWorldQueryTimingProbe [--tracy] [--transform]\n", stderr);
            return 2;
        }
    }
    try
    {
        if (capture)
        {
            wait_for_tracy();
        }
        auto services = require(cue::create_windows_thread_services());
        auto four = require(cue::JobSystem::create({4}, *services.threadFactory, *services.waiter));
        std::fprintf(stderr, "seed=%u warmup=%d page_bytes=%zu tracing=%s\n", k_seed, k_warmup,
                     k_pageValues * sizeof(std::uint32_t), capture ? "on" : "off");
        std::puts("config,ecs_storage,path,entities_or_values,matches,workers,candidates,visits,samples,avg_ns,p95_ns,max_ns");
        if (transform)
        {
            constexpr Scenario k_cases[] = {{8192, 819}, {8192, 7373}, {32768, 29491}};
            for (const auto scenario : k_cases)
            {
                measure_transform_scene(capture, scenario, *four);
            }
            std::fputs("Verified all render snapshot transforms and mesh IDs.\n", stderr);
        }
        else
        {
            auto one = require(cue::JobSystem::create({1}, *services.threadFactory, *services.waiter));
            constexpr Scenario k_cases[] = {{8192, 82}, {8192, 819}, {8192, 7373}, {65536, 6554}, {65536, 58982}};
            for (const auto scenario : k_cases)
            {
                const auto fixture = make_fixture(scenario);
                measure_query(capture, scenario, fixture);
                const auto serial = measure_update(capture, scenario, fixture, nullptr);
                const auto single = measure_update(capture, scenario, fixture, one.get());
                const auto parallel = measure_update(capture, scenario, fixture, four.get());
                if (serial != single || serial != parallel)
                {
                    throw std::runtime_error("Serial and parallel World results differ");
                }
                require(fixture.world->shutdown());
            }
            measure_layout(capture);
            std::fputs("Verified Query order, all World values, and all paged values.\n", stderr);
        }
#if defined(CUE_ECS_BENCH_TRACY)
        if (capture && !TracyIsConnected)
        {
            throw std::runtime_error("TracyX disconnected during capture");
        }
#endif
        return 0;
    }
    catch (const std::exception &a_error)
    {
        std::fprintf(stderr, "%s\n", a_error.what());
        return 1;
    }
}

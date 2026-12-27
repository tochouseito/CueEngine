#include "GameNavigation.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include <Assets/AssetIdentifiers.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/NavigationComponent.h>
#include <Runtime/Components/PhysicsComponents.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <SceneRuntime/NavigationBake.h>

#include "SceneStreaming.h"

namespace cue
{
namespace
{
/// @brief 親がある Agent では親の逆行列を通し、ゲーム側の Local 回転と Scale は保持する
[[nodiscard]] bool apply_position(World &a_world, EntityHandle a_entity, math::float3 a_position)
{
    const auto parent = a_world.parent(a_entity);
    if (!parent.has_value())
    {
        return false;
    }
    if (const auto &owner = *parent.try_value())
    {
        auto base = a_world.get_component<TransformComponent>(*owner);
        if (!base.has_value() || !*base.try_value())
        {
            return false;
        }
        auto inverse = math::inverse((*base.try_value())->world_matrix());
        if (!inverse.has_value())
        {
            return false;
        }
        auto relative = math::transform_point(a_position, *inverse.try_value());
        if (!relative.has_value())
        {
            return false;
        }
        a_position = relative.take_value();
    }
    auto component = a_world.get_component<TransformComponent>(a_entity);
    if (!component.has_value() || !*component.try_value())
    {
        return false;
    }
    auto &transform = **component.try_value();
    auto local = transform.local();
    local.position = a_position;
    return transform.set_local(local).has_value();
}
} // namespace

WorldSystemDesc GameNavigation::describe() const
{
    WorldSystemDesc desc;
    desc.phase = WorldSystemPhase::PostUpdate;
    desc.id = "cue.navigation";
    desc.before = {"cue.animation", "cue.physics"};
    return desc;
}

GameNavigation::GameNavigation(JobSystem *a_jobs, const SceneStreaming *a_scenes, SceneInstanceHandle a_startup,
                               const std::string &a_bake)
    : m_jobs(a_jobs), m_scenes(a_scenes), m_startup(a_startup)
{
    if (!a_bake.empty())
    {
        m_startupBake = std::make_shared<const std::string>(a_bake);
    }
}

Result<void> GameNavigation::Build::run(std::stop_token a_stop)
{
    if (a_stop.stop_requested())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GameNavigation.cancelled"});
    }
    if (bake)
    {
        auto restored = Navigation::from_bake(*bake, input->geometry, profile, a_stop);
        if (restored.has_value())
        {
            output = restored.take_value();
            return Result<void>::success();
        }
        if (a_stop.stop_requested())
        {
            return Result<void>::failure(*restored.try_error());
        }
    }

    // 再生成は公開済みの不変タイルを基準に行う。取消済みの中間世代は再利用しない
    auto built = previous ? Navigation::rebuild(previous, input->geometry, a_stop)
                          : Navigation::build(input->geometry, profile, a_stop);
    if (!built.has_value())
    {
        return Result<void>::failure(*built.try_error());
    }
    output = built.take_value();
    return Result<void>::success();
}

bool GameNavigation::resolve_shape(World &a_world, EntityHandle a_id, NavigationGeometry &a_geometry)
{
    auto &settings = a_geometry.settings;
    if (settings.source == NavigationSource::Box || settings.role == NavigationRole::Link)
    {
        return true;
    }
    if (settings.source == NavigationSource::Collider)
    {
        const auto collider = a_world.find_component<const ColliderComponent>(a_id);
        if (!collider.has_value() || !*collider.try_value() || !(*collider.try_value())->is_active())
        {
            return false;
        }
        const auto &shape = **collider.try_value();
        a_geometry.world = navigation_collider_matrix(a_geometry.world, shape.offset);
        if (shape.shape == ColliderShape::Box || shape.shape == ColliderShape::Box2D)
        {
            settings.source = NavigationSource::Box;
            settings.halfExtents = shape.halfExtents;
            return true;
        }
        if (shape.shape == ColliderShape::Sphere || shape.shape == ColliderShape::Capsule)
        {
            const float height = shape.shape == ColliderShape::Capsule ? shape.halfHeight : 0.0f;
            auto &cache = m_shapes[{"", {}, shape.radius, height}];
            if (!cache.triangles)
            {
                auto converted = navigation_sphere_triangles(shape.radius, height);
                if (!converted.has_value())
                {
                    return false;
                }
                cache.triangles = converted.take_value();
            }
            cache.used = true;
            a_geometry.triangles = cache.triangles;
            return true;
        }
    }

    // Static Mesh、地形および Mesh Collider は同じ描画区画のローカル三角形を参照する
    const auto renderer = a_world.find_component<const MeshRendererComponent>(a_id);
    if (!renderer.has_value() || !*renderer.try_value())
    {
        return false;
    }
    const auto &source = **renderer.try_value();
    const auto mesh = source.mesh_id();
    const auto section = source.model_mesh_index();
    const auto builtin = is_builtin_mesh_id(mesh);
    auto model = !builtin && m_scenes ? m_scenes->model(mesh) : nullptr;
    if (!builtin && !model)
    {
        return false;
    }
    auto &cache = m_shapes[{std::string(mesh), section, 0.0f, 0.0f}];
    if (!cache.triangles || cache.model != model)
    {
        auto converted = builtin ? navigation_builtin_triangles(mesh) : navigation_model_triangles(*model, section);
        if (!converted.has_value())
        {
            return false;
        }
        cache.model = std::move(model);
        cache.triangles = converted.take_value();
    }
    cache.used = true;
    a_geometry.triangles = cache.triangles;
    return true;
}

Result<void> GameNavigation::collect(World &a_world)
{
    for (auto &[_, shape] : m_shapes)
    {
        shape.used = false;
    }
    for (auto &[_, island] : m_islands)
    {
        island.collected.geometry.clear();
        island.collected.scenes.clear();
        island.collected.complete = true;
        for (auto &[key, group] : island.groups)
        {
            group.ids.clear();
            group.actors.clear();
        }
    }

    // Script が動かした床や障害物は同一 Tick で検出する。未使用 Scene で全 Transform を再同期しない
    bool any = false;
    auto present = a_world.for_each<const NavigationComponent>([&](EntityHandle, const NavigationComponent &)
    {
        any = true;
        return Result<void>::success();
    });
    if (!present.has_value() || !any)
    {
        m_islands.clear();
        m_shapes.clear();
        return present;
    }
    auto sync = a_world.refresh_world_transforms();
    if (!sync.has_value())
    {
        return sync;
    }
    return a_world.for_each<const NavigationComponent, const TransformComponent>(
        [&](EntityHandle a_id, const NavigationComponent &a_nav, const TransformComponent &a_transform)
    {
        const auto &s = a_nav.settings;
        if (!s.isEnabled && s.role != NavigationRole::Link)
        {
            return Result<void>::success();
        }
        const auto instance = a_world.scene_instance(a_id);
        if (!instance.has_value())
        {
            return Result<void>::failure(*instance.try_error());
        }
        const auto scene = *instance.try_value();
        const auto id = s.connectionGroup;
        auto &island = m_islands[{id, id ? 0u : scene.index, id ? 0ull : scene.generation}];
        auto &members = island.collected.scenes;
        if (std::ranges::find(members, scene) == members.end())
        {
            members.push_back(scene);
        }
        if (s.role != NavigationRole::Agent)
        {
            auto &shape = island.collected.geometry.emplace_back(NavigationGeometry{s, a_transform.world_matrix(), {}});
            if (!resolve_shape(a_world, a_id, shape))
            {
                // 未解決の障害物を無視して通過させず、次の更新で公開済み資源を再確認する
                island.collected.complete = false;
            }
        }
        else
        {
            auto &group = island.groups[{s.radius, s.height, s.maxStep, s.maxSlope}];
            group.ids.push_back(a_id);
            group.profile = s;
            group.actors.push_back({a_transform.world_pose().position, a_nav.destination, s.speed, a_nav.status});
        }
        return Result<void>::success();
    });
}

Result<void> GameNavigation::advance(Island &a_island, Group &a_group)
{
    if (auto &work = a_group.pending)
    {
        // Scene が同じ Slot へ再ロードされた場合も世代と全入力を照合してから公開する
        const auto &build = *work->build;
        const bool current = build.revision == a_island.revision && build.input->scenes == a_island.current->scenes;
        if (!current)
        {
            work->stop.request_stop();
        }
        auto state = m_jobs->status(work->job);
        if (!state.has_value())
        {
            return Result<void>::failure(*state.try_error());
        }
        if (*state.try_value() == JobStatus::Pending || *state.try_value() == JobStatus::Running)
        {
            // 同じ体格で同時に実行する Job は 1 件。古い要求を回収してから最新の差分を一度だけ送る
            return Result<void>::success();
        }
        const auto done = m_jobs->wait(work->job);
        if (current)
        {
            a_group.mesh = done.has_value() ? std::move(work->build->output) : nullptr;
            a_group.applied = a_island.revision;
        }
        work.reset();
    }
    if (a_group.applied == a_island.revision)
    {
        return Result<void>::success();
    }
    if (!a_island.current->complete || a_island.current->geometry.empty())
    {
        a_group.mesh.reset();
        a_group.applied = a_island.revision;
        return Result<void>::success();
    }

    auto item = std::make_shared<Build>();
    item->revision = a_island.revision;
    item->input = a_island.current;
    item->profile = a_group.profile;
    if (a_group.mesh)
    {
        item->previous = a_group.mesh->snapshot();
    }
    else if (item->input->scenes.size() == 1)
    {
        const auto scene = item->input->scenes.front();
        item->bake = scene == m_startup ? m_startupBake : (m_scenes ? m_scenes->navigation_bake(scene) : nullptr);
    }
    if (!m_jobs || m_jobs->worker_count() == 0)
    {
        // Worker 無効時は同一の変換を同期実行し、将来の wait を必要とする Job を作らない
        auto done = item->run({});
        a_group.mesh = done.has_value() ? std::move(item->output) : nullptr;
        a_group.applied = a_island.revision;
        return Result<void>::success();
    }
    auto work = std::make_unique<Pending>();
    work->build = item;
    auto job = m_jobs->submit([item, cancel = work->stop](std::stop_token a_stop) mutable
    {
        // World と JobSystem のどちらの終了からも、実行中のタイル処理へ停止要求を届ける
        std::stop_callback shutdown(a_stop, [&cancel] { cancel.request_stop(); });
        return item->run(cancel.get_token());
    });
    if (!job.has_value())
    {
        if (job.try_error()->operation == "JobSystem.submit.full")
        {
            return Result<void>::success();
        }
        return Result<void>::failure(*job.try_error());
    }
    work->job = job.take_value();
    a_group.pending = std::move(work);
    return Result<void>::success();
}

Result<void> GameNavigation::update(World &a_world, const WorldUpdateContext &a_context)
{
    if (m_scenes && !m_scenes->has_startup())
    {
        m_startupBake.reset();
    }
    auto gathered = collect(a_world);
    if (!gathered.has_value())
    {
        return gathered;
    }
    std::erase_if(m_shapes, [](const auto &a_shape) { return !a_shape.second.used; });

    const auto seconds = (std::max)(std::chrono::duration<float>(a_context.deltaTime).count(), 0.0f);
    for (auto &[_, island] : m_islands)
    {
        std::erase_if(island.groups, [](const auto &a_pair) { return a_pair.second.ids.empty(); });
        if (!island.current || *island.current != island.collected)
        {
            ++island.revision;
            island.current = std::make_shared<const Input>(island.collected);
        }
        for (auto &[key, group] : island.groups)
        {
            const bool changed = group.applied != island.revision;
            auto advanced = advance(island, group);
            if (!advanced.has_value())
            {
                return advanced;
            }
            const bool waiting = group.applied != island.revision;
            if (group.ids != group.previousIds)
            {
                // 地形が同じなら Agent 数や並びだけを更新し、タイルを捨てない
                if (group.mesh)
                {
                    group.mesh->reset_actors();
                }
                group.previousIds = group.ids;
            }
            if (changed)
            {
                for (auto &actor : group.actors)
                {
                    if (actor.status != NavigationStatus::Idle && actor.status != NavigationStatus::Arrived)
                    {
                        actor.status = NavigationStatus::Pending;
                    }
                }
            }
            if (!waiting && group.mesh && !group.mesh->update(group.actors, seconds).has_value())
            {
                group.mesh.reset();
            }
            for (std::size_t i = 0; i < group.ids.size(); ++i)
            {
                const auto id = group.ids[i];
                auto component = a_world.get_component<NavigationComponent>(id);
                if (!component.has_value() || !*component.try_value())
                {
                    continue;
                }
                auto &agent = **component.try_value();
                const auto &actor = group.actors[i];
                if (agent.status == NavigationStatus::Idle || agent.status == NavigationStatus::Arrived)
                {
                    continue;
                }
                // 経路の再計算が終わるまで最後の安全な座標を保持する
                agent.status = waiting ? NavigationStatus::Pending
                                       : group.mesh ? actor.status : NavigationStatus::Unreachable;
                if ((agent.status == NavigationStatus::Moving || agent.status == NavigationStatus::Arrived) &&
                    !apply_position(a_world, id, actor.position))
                {
                    agent.status = NavigationStatus::Unreachable;
                }
            }
        }
    }
    // Agent 不在でも接続先の床は次の要求まで維持し、Scene 世代が消えた島は破棄する
    std::erase_if(m_islands, [](const auto &a_item) { return a_item.second.collected.scenes.empty(); });
    return Result<void>::success();
}

Result<void> GameNavigation::shutdown(World &)
{
    m_islands.clear();
    m_shapes.clear();
    m_startupBake.reset();
    return Result<void>::success();
}
} // namespace cue

#include <Runtime/World.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory_resource>
#include <ranges>
#include <thread>
#include <utility>
#include <vector>

#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/TransformComponent.h>

namespace cue
{
Result<void> World::set_parent(EntityHandle a_child, EntityHandle a_parent)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!live(a_child) || (a_parent != EntityHandle{} && !live(a_parent)))
    {
        return Result<void>::failure(invalid_handle("World.set_parent"));
    }
    auto &storage = *m_entityStorage;
    auto &child = storage.slots[a_child.index];
    if (a_parent != EntityHandle{} && storage.slots[a_parent.index].instance != child.instance)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "World.set_parent.instance"});
    }
    for (auto ancestor = a_parent; live(ancestor); ancestor = storage.slots[ancestor.index].parent)
    {
        if (ancestor == a_child)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "World.set_parent.cycle"});
        }
    }

    if (must_defer())
    {
        const bool pooled = m_instances[child.instance.index].isPooled;
        return defer([a_child, a_parent, pooled](World &a_world)
        {
            // 予約後に親子ごと返却された場合は、次の貸出に旧世代の変更を適用しない
            if (pooled && !a_world.live(a_child))
            {
                return Result<void>::success();
            }
            return a_world.set_parent(a_child, a_parent);
        });
    }
    auto structure = check_structure();
    if (!structure.has_value())
    {
        return structure;
    }
    if (child.parent == a_parent)
    {
        return Result<void>::success();
    }

    storage.parentCount -= child.parent != EntityHandle{};
    storage.parentCount += a_parent != EntityHandle{};
    child.parent = a_parent;
    storage.isHierarchyDirty = true;
    return Result<void>::success();
}

Result<std::optional<EntityHandle>> World::parent(EntityHandle a_child) const
{
    using parentResult = Result<std::optional<EntityHandle>>;
    auto access = check_access();
    if (!access.has_value())
    {
        return parentResult::failure(*access.try_error());
    }
    if (!live(a_child))
    {
        return parentResult::failure(invalid_handle("World.parent"));
    }
    const auto parent = m_entityStorage->slots[a_child.index].parent;
    return parentResult::success(live(parent) ? std::optional{parent} : std::nullopt);
}

Result<bool> World::is_active(EntityHandle a_entity) const
{
    auto access = check_access();
    if (!access.has_value())
    {
        return Result<bool>::failure(*access.try_error());
    }
    if (!live(a_entity))
    {
        return Result<bool>::failure(invalid_handle("World.is_active"));
    }
    return Result<bool>::success(m_ecs->is_entity_active(m_entityStorage->slots[a_entity.index].entity));
}

Result<SceneInstanceHandle> World::scene_instance(EntityHandle a_entity) const
{
    auto access = check_access();
    if (!access.has_value())
    {
        return Result<SceneInstanceHandle>::failure(*access.try_error());
    }
    if (!live(a_entity))
    {
        return Result<SceneInstanceHandle>::failure(invalid_handle("World.scene_instance"));
    }
    return Result<SceneInstanceHandle>::success(m_entityStorage->slots[a_entity.index].instance);
}

Result<bool> World::is_alive(SceneInstanceHandle a_instance) const
{
    if (std::this_thread::get_id() != m_owner)
    {
        return Result<bool>::failure({ErrorCategory::WrongThread, "World.owner_thread"});
    }
    return Result<bool>::success(m_lifecycle != Lifecycle::Failed && live(a_instance));
}

Result<void> World::set_active(EntityHandle a_entity, bool a_active)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!live(a_entity))
    {
        return Result<void>::failure(invalid_handle("World.set_active"));
    }
    m_ecs->set_entity_active(m_entityStorage->slots[a_entity.index].entity, a_active);
    if (!a_active && m_mainCamera.target == a_entity)
    {
        m_mainCamera = {};
    }
    return Result<void>::success();
}

Result<math::floatTransform> World::current_world_pose(EntityHandle a_entity)
{
    using poseResult = Result<math::floatTransform>;
    auto target = get_component<const TransformComponent>(a_entity);
    if (!target.has_value())
    {
        return poseResult::failure(*target.try_error());
    }

    // Start 中も全 World の同期は行わず、必要な親だけを辿る。Transform のない中間 Entity は飛ばす
    try
    {
        const auto &slots = m_entityStorage->slots;
        if (!live(slots[a_entity.index].parent) && !m_entityStorage->isHierarchyDirty && !(*target.try_value())->is_dirty())
        {
            return poseResult::success((*target.try_value())->world_pose());
        }
        std::vector<const TransformComponent *> parents;
        for (auto id = slots[a_entity.index].parent; live(id); id = slots[id.index].parent)
        {
            if (const auto *parent = m_ecs->get_component<TransformComponent>(slots[id.index].entity))
            {
                parents.push_back(parent);
            }
        }

        // 複製上で通常の同期処理を再利用し、非均一 Scale 下の回転も描画側と揃える
        TransformComponent pose;
        bool hasParent = false;
        for (const auto *source : parents | std::views::reverse)
        {
            auto next = *source;
            auto result = next.synchronize(hasParent ? &pose : nullptr, true);
            if (!result.has_value())
            {
                return poseResult::failure(*result.try_error());
            }
            pose = next;
            hasParent = true;
        }
        auto current = **target.try_value();
        auto result = current.synchronize(hasParent ? &pose : nullptr, true);
        if (!result.has_value())
        {
            return poseResult::failure(*result.try_error());
        }
        return poseResult::success(current.world_pose());
    }
    catch (...)
    {
        return fail_exception<math::floatTransform>("World.current_world_pose.exception");
    }
}

Result<bool> World::can_be_main_camera(EntityHandle a_entity)
{
    if (!live(a_entity))
    {
        return Result<bool>::success(false);
    }
    auto active = is_active(a_entity);
    if (!active.has_value() || !*active.try_value())
    {
        return active;
    }
    auto camera = find_component<const CameraComponent>(a_entity);
    if (!camera.has_value())
    {
        return Result<bool>::failure(*camera.try_error());
    }
    auto transform = find_component<const TransformComponent>(a_entity);
    if (!transform.has_value())
    {
        return Result<bool>::failure(*transform.try_error());
    }
    return Result<bool>::success(*camera.try_value() && (*camera.try_value())->is_active() && *transform.try_value() &&
                                 (*transform.try_value())->is_active());
}

Result<void> World::set_main_camera(EntityHandle a_entity, double a_blendSeconds)
{
    return select_camera(a_entity, a_blendSeconds, false);
}

Result<std::uint64_t> World::push_camera_override(EntityHandle a_entity, double a_blendSeconds)
{
    using result = Result<std::uint64_t>;
    auto selected = select_camera(a_entity, a_blendSeconds, true);
    return selected.has_value() ? result::success(m_lastCameraOverride) : result::failure(*selected.try_error());
}

Result<void> World::release_camera_override(std::uint64_t a_id)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    const auto found = std::ranges::find(m_cameraOverrides, a_id, &CameraOverride::id);
    if (found != m_cameraOverrides.end())
    {
        // 重なった区間が開始順に終了しても、既に終了した Camera を復元しない
        auto &destination = found + 1 == m_cameraOverrides.end() ? m_mainCamera : (found + 1)->previous;
        destination = std::move(found->previous);
        m_cameraOverrides.erase(found);
    }
    return Result<void>::success();
}

Result<void> World::select_camera(EntityHandle a_entity, double a_blendSeconds, bool a_temporary)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!std::isfinite(a_blendSeconds) || a_blendSeconds < 0)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "World.main_camera.duration"});
    }
    if (a_entity != EntityHandle{})
    {
        auto valid = can_be_main_camera(a_entity);
        if (!valid.has_value())
        {
            return Result<void>::failure(*valid.try_error());
        }
        if (!*valid.try_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "World.main_camera.invalid"});
        }
    }
    MainCameraState next;
    next.target = a_entity;
    if (a_entity != EntityHandle{} && a_blendSeconds > 0)
    {
        // 切り替え元の破棄後も補間を続けられるよう、割り込み時点で映っている視点を固定する
        auto current = main_camera_base();
        if (!current.has_value())
        {
            return Result<void>::failure(*current.try_error());
        }
        if (const auto source = current.take_value())
        {
            next.source = *source;
            next.duration = a_blendSeconds;
        }
    }
    if (a_temporary)
    {
        if (a_entity == EntityHandle{} || m_lastCameraOverride == (std::numeric_limits<std::uint64_t>::max)())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "World.camera_override.invalid"});
        }
        try
        {
            auto &entry = m_cameraOverrides.emplace_back();
            entry.id = ++m_lastCameraOverride;
            entry.previous = std::move(m_mainCamera);
        }
        catch (...)
        {
            return fail_exception<void>("World.camera_override.allocate");
        }
    }
    else
    {
        m_cameraOverrides.clear();
    }
    m_mainCamera = std::move(next);
    return Result<void>::success();
}

Result<std::optional<EntityHandle>> World::main_camera()
{
    using cameraResult = Result<std::optional<EntityHandle>>;
    auto access = check_access();
    if (!access.has_value())
    {
        return cameraResult::failure(*access.try_error());
    }
    if (m_mainCamera.target == EntityHandle{})
    {
        return cameraResult::success(std::nullopt);
    }
    auto valid = can_be_main_camera(m_mainCamera.target);
    if (!valid.has_value())
    {
        return cameraResult::failure(*valid.try_error());
    }
    if (!*valid.try_value())
    {
        m_mainCamera = {};
        return cameraResult::success(std::nullopt);
    }
    return cameraResult::success(m_mainCamera.target);
}

Result<std::optional<CameraView>> World::main_camera_base()
{
    using viewResult = Result<std::optional<CameraView>>;
    auto selected = main_camera();
    if (!selected.has_value())
    {
        return viewResult::failure(*selected.try_error());
    }
    const auto target = selected.take_value();
    if (!target)
    {
        return viewResult::success(std::nullopt);
    }

    // 進行中も親子の移動・経路の更新・画角の変更を毎回終点に反映する
    auto camera = get_component<const CameraComponent>(*target);
    if (!camera.has_value())
    {
        return viewResult::failure(*camera.try_error());
    }
    auto pose = current_world_pose(*target);
    if (!pose.has_value())
    {
        return viewResult::failure(*pose.try_error());
    }
    CameraView view{pose.take_value(), camera.take_value()->projection()};
    if (m_mainCamera.duration == 0)
    {
        return viewResult::success(view);
    }
    const auto &source = m_mainCamera.source;
    if (m_mainCamera.elapsed == 0)
    {
        return viewResult::success(source);
    }
    const auto t = static_cast<float>(m_mainCamera.elapsed / m_mainCamera.duration);
    auto rotation = math::slerp(source.pose.rotation, view.pose.rotation, t);
    if (!rotation.has_value())
    {
        return viewResult::failure(*rotation.try_error());
    }
    view.pose.position = math::lerp(source.pose.position, view.pose.position, t);
    view.pose.rotation = rotation.take_value();
    // Near / Far も同じ割合で変え、切り替えた瞬間にクリップ範囲だけが飛ぶのを防ぐ
    const auto &from = source.projection;
    auto &to = view.projection;
    to.verticalFovRadians = std::lerp(from.verticalFovRadians, to.verticalFovRadians, t);
    to.nearClip = std::lerp(from.nearClip, to.nearClip, t);
    to.farClip = std::lerp(from.farClip, to.farClip, t);
    return viewResult::success(view);
}

void World::rebuild_hierarchy_order()
{
    auto &storage = *m_entityStorage;
    auto &order = storage.hierarchyOrder;
    order.clear();
    order.reserve(storage.slots.size());
    std::pmr::vector<bool> visited(storage.slots.size(), false, order.get_allocator().resource());
    for (std::size_t index = 0; index < storage.slots.size(); ++index)
    {
        if (storage.slots[index].state != SlotState::Live || visited[index])
        {
            continue;
        }
        const auto start = order.size();
        auto current = index;
        // 一つの経路を逆順に追加する。すでに追加した祖先は走査し直さない
        while (!visited[current])
        {
            visited[current] = true;
            order.push_back(current);
            const auto parent = storage.slots[current].parent;
            if (!live(parent))
            {
                break;
            }
            current = parent.index;
        }
        std::reverse(order.begin() + start, order.end());
    }
}

Result<void> World::refresh_world_transforms()
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    // Script の Effect 終了通知は System の確定後に届く。描画への引き渡し前にも同期を許可する
    const bool canRefresh = m_lifecycle == Lifecycle::Running && (m_phase == Phase::Updating || m_phase == Phase::Idle);
    if (!canRefresh || m_isIterating || m_isMutating)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "World.refresh_world_transforms"});
    }
    auto permission = check_component_access(ecs::ComponentID<TransformComponent>(), true);
    if (!permission.has_value())
    {
        return permission;
    }
    return synchronize_transforms();
}

Result<void> World::synchronize_transforms()
{
    // 未使用の型を Archetype の Bit で照会しない。型 ID が上限外でも Pool がなければ同期不要
    auto *pool = m_ecs->get_component_pool<TransformComponent>();
    if (!pool)
    {
        return Result<void>::success();
    }

    auto &storage = *m_entityStorage;
    const bool isHierarchyDirty = storage.isHierarchyDirty;
    if (storage.parentCount == 0)
    {
        // 親参照を持たない World は従来の順次走査で更新する
        for (const auto &entry : storage.slots)
        {
            if (entry.state != SlotState::Live)
            {
                continue;
            }
            if (auto *transform = pool->get_component(entry.entity))
            {
                auto result = transform->synchronize(nullptr, isHierarchyDirty);
                if (!result.has_value())
                {
                    return result;
                }
            }
        }
        storage.isHierarchyDirty = false;
        return Result<void>::success();
    }

    if (isHierarchyDirty)
    {
        rebuild_hierarchy_order();
    }
    for (const auto index : storage.hierarchyOrder)
    {
        auto &entry = storage.slots[index];
        auto *transform = pool->get_component(entry.entity);
        const auto *parent = live(entry.parent) ? &storage.slots[entry.parent.index] : nullptr;
        const auto inheritedSource = parent ? parent->transformSource : k_invalidSlot;
        const auto source = transform ? index : inheritedSource;
        // Transform を持たない中間 Object は祖先の座標系をそのまま渡す
        entry.isWorldChanged = isHierarchyDirty || entry.transformSource != source ||
                               (parent && parent->isWorldChanged) || (transform && transform->is_dirty());
        entry.transformSource = source;
        if (transform && entry.isWorldChanged)
        {
            const auto *parentTransform =
                inheritedSource == k_invalidSlot ? nullptr : pool->get_component(storage.slots[inheritedSource].entity);
            auto result = transform->synchronize(parentTransform, true);
            if (!result.has_value())
            {
                return result;
            }
        }
    }
    storage.isHierarchyDirty = false;
    return Result<void>::success();
}
} // namespace cue

#include <Runtime/World.h>

#include <algorithm>
#include <memory_resource>
#include <thread>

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
        return defer([a_child, a_parent](World &a_world) { return a_world.set_parent(a_child, a_parent); });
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
    if (!a_active && m_mainCamera == a_entity)
    {
        m_mainCamera = {};
    }
    return Result<void>::success();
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

Result<void> World::set_main_camera(EntityHandle a_entity)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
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
    m_mainCamera = a_entity;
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
    if (m_mainCamera == EntityHandle{})
    {
        return cameraResult::success(std::nullopt);
    }
    auto valid = can_be_main_camera(m_mainCamera);
    if (!valid.has_value())
    {
        return cameraResult::failure(*valid.try_error());
    }
    if (!*valid.try_value())
    {
        m_mainCamera = {};
        return cameraResult::success(std::nullopt);
    }
    return cameraResult::success(m_mainCamera);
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

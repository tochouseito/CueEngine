#include <Runtime/ObjectPool.h>

#include <algorithm>
#include <limits>
#include <new>
#include <thread>
#include <utility>

#include <Foundation/ScopedFlag.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/World.h>

namespace cue
{
struct ObjectPool::Member final
{
    std::uint32_t index;
    bool isActive;
    EntityHandle parent;
    ecs::Prototype initial;
};

struct ObjectPool::Slot final
{
    SceneInstanceHandle instance;
    std::vector<Member> members;
    std::optional<std::uint32_t> root;
    State state = State::Available;
};

ObjectPool::ObjectPool(ConstructionKey, World &a_world, ObjectPoolSettings a_settings, factory a_create)
    : m_world(a_world), m_lifetime(a_world.m_poolLifetime), m_settings(a_settings), m_create(std::move(a_create))
{
}

bool ObjectPoolSettings::valid() const noexcept
{
    return maxCapacity && initialCapacity <= maxCapacity && (growth || initialCapacity == maxCapacity) &&
           maxCapacity <= (std::numeric_limits<std::uint32_t>::max)();
}

Result<std::unique_ptr<ObjectPool>> ObjectPool::create(World &a_world, ObjectPoolSettings a_settings, factory a_create)
{
    using poolResult = Result<std::unique_ptr<ObjectPool>>;
    auto access = a_world.check_structure();
    if (!access.has_value())
    {
        return poolResult::failure(*access.try_error());
    }
    if (!a_create || !a_settings.valid())
    {
        return poolResult::failure({ErrorCategory::InvalidArgument, "ObjectPool.settings"});
    }
    try
    {
        if (!a_world.m_poolLifetime)
        {
            a_world.m_poolLifetime = std::make_shared<World::PoolLifetime>();
        }
        auto pool = std::make_unique<ObjectPool>(ConstructionKey{}, a_world, a_settings, std::move(a_create));
        auto prepared = pool->grow(a_settings.initialCapacity);
        if (!prepared.has_value())
        {
            return poolResult::failure(*prepared.try_error());
        }
        return poolResult::success(std::move(pool));
    }
    catch (const std::bad_alloc &)
    {
        return poolResult::failure({ErrorCategory::PlatformFailure, "ObjectPool.storage"});
    }
}

ObjectPool::~ObjectPool()
{
    discard_after(0);
}

Result<void> ObjectPool::check_access(bool a_structural) const
{
    if (m_lifetime.expired())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ObjectPool.world_stopped"});
    }
    auto access = a_structural ? m_world.check_structure() : m_world.check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_isGrowing || m_world.m_isFlushingReturns)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ObjectPool.reentry"});
    }
    return Result<void>::success();
}

void ObjectPool::discard_after(std::size_t a_size) noexcept
{
    // 生成処理が World を停止してから失敗を返す場合も、解放済みの管理配列に触れない
    if (m_lifetime.expired() || m_world.m_phase == World::Phase::Stopping)
    {
        m_slots.clear();
        return;
    }
    // 破棄時に貸出が残っていても、外部の Script・物理状態は通常の返却と同じ境界で回収する
    if (a_size == 0 && !m_isGrowing && m_world.check_structure().has_value())
    {
        for (auto &slot : m_slots)
        {
            if (slot.state == State::InUse)
            {
                auto retired = retire(slot);
                if (!retired.has_value())
                {
                    m_world.record_failure(std::move(*retired.try_error()));
                    return;
                }
                slot.state = State::Pending;
            }
        }
        if (!m_world.flush_pool_returns().has_value())
        {
            return;
        }
    }
    while (m_slots.size() > a_size)
    {
        try
        {
            auto &slot = m_slots.back();
            // 未公開の増設途中を含め、通常の Instance 破棄へ所有権を戻す
            auto &instance = m_world.m_instances[slot.instance.index];
            if (instance.state == World::SlotState::Parked)
            {
                set_visible(slot, true);
            }
            instance.isPooled = false;
            auto removed = m_world.destroy_scene_instance(slot.instance);
            if (!removed.has_value())
            {
                m_world.record_failure(std::move(*removed.try_error()));
                return;
            }
            m_slots.pop_back();
        }
        catch (...)
        {
            // ECS の部分破棄は再試行せず、残る実体を World の停止処理で一括回収する
            m_world.record_failure({ErrorCategory::Fatal, "Pool.cleanup"});
            return;
        }
    }
}

Result<void> ObjectPool::grow(std::size_t a_count)
{
    const auto start = m_slots.size();
    const auto end = start + a_count;
    ScopedFlag growing(m_isGrowing);
    try
    {
        // 貸出、返却、返却確定で管理配列の確保が発生しないよう、増設時にまとめて予約する
        if (m_slots.capacity() < end)
        {
            const auto capacity = (std::max)(end, start + (std::min)(start, m_settings.maxCapacity - start));
            m_slots.reserve(capacity);
        }
        m_available.reserve(m_slots.capacity());
        m_pending.reserve(m_slots.capacity());
        while (m_slots.size() < end)
        {
            auto created = m_create(m_world);
            if (m_lifetime.expired())
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "ObjectPool.world_stopped"});
            }
            if (!created.has_value())
            {
                discard_after(start);
                return Result<void>::failure(*created.try_error());
            }
            const auto instance = created.take_value();
            if (!m_world.live(instance) || m_world.m_instances[instance.index].isPooled)
            {
                discard_after(start);
                return Result<void>::failure({ErrorCategory::InvalidArgument, "ObjectPool.factory_instance"});
            }

            // ここから先で失敗しても、この個体を含めて破棄できるよう先に所有する
            auto &slot = m_slots.emplace_back();
            slot.instance = instance;
            auto entities = m_world.entities(instance);
            if (!entities.has_value() || entities.try_value()->empty())
            {
                discard_after(start);
                return Result<void>::failure(entities.has_value()
                                                 ? Error{ErrorCategory::InvalidArgument, "ObjectPool.empty_instance"}
                                                 : *entities.try_error());
            }
            slot.members.reserve(entities.try_value()->size());
            std::size_t roots = 0;
            for (const auto entity : *entities.try_value())
            {
                const auto &entry = m_world.m_entityStorage->slots[entity.index];
                if (entry.parent == EntityHandle{})
                {
                    slot.root = entity.index;
                    ++roots;
                }
                // 実体化で解決済みの Component を一度だけ保存する。Asset の共有参照もここで保持する
                slot.members.push_back({entity.index, m_world.m_ecs->is_entity_active(entry.entity), entry.parent,
                                        ecs::Prototype::from_entity(*m_world.m_ecs, entry.entity)});
            }
            if (roots != 1)
            {
                slot.root.reset();
            }
            m_world.m_instances[instance.index].isPooled = true;
            m_world.m_instances[instance.index].poolSlot = m_slots.size() - 1;
            auto parked = retire(slot);
            if (!parked.has_value())
            {
                discard_after(start);
                return parked;
            }
            bind_references(slot);
        }
        // 全個体が揃ってから待機列へ登録する。作成順に取り出せるよう逆に積む
        for (auto index = end; index > start; --index)
        {
            m_available.push_back(index - 1);
        }
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        discard_after(start);
        return Result<void>::failure({ErrorCategory::PlatformFailure, "ObjectPool.storage"});
    }
    catch (...)
    {
        discard_after(start);
        return Result<void>::failure({ErrorCategory::Fatal, "ObjectPool.factory_exception"});
    }
}

void ObjectPool::set_visible(Slot &a_slot, bool a_visible)
{
    const auto state = a_visible ? World::SlotState::Live : World::SlotState::Parked;
    m_world.m_instances[a_slot.instance.index].state = state;
    auto &storage = *m_world.m_entityStorage;
    for (const auto &member : a_slot.members)
    {
        auto &entry = storage.slots[member.index];
        entry.state = state;
        m_world.m_ecs->set_entity_active(entry.entity, a_visible && member.isActive);
    }
    if (storage.parentCount != 0)
    {
        storage.isHierarchyDirty = true;
    }
}

Result<void> ObjectPool::retire(Slot &a_slot)
{
    auto &slots = m_world.m_entityStorage->slots;
    auto &instance = m_world.m_instances[a_slot.instance.index];
    constexpr auto k_last = (std::numeric_limits<std::uint64_t>::max)();
    if (instance.generation == k_last || std::ranges::any_of(a_slot.members, [&](const Member &a_member)
                                                             { return slots[a_member.index].generation == k_last; }))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ObjectPool.generation_exhausted"});
    }

    // Callback の途中では公開状態と世代だけを更新し、借用された Component には触れない
    if (a_slot.state == State::InUse)
    {
        m_world.m_hasPoolReturns = true;
    }
    a_slot.instance.generation = ++instance.generation;
    for (const auto &member : a_slot.members)
    {
        if (m_world.m_mainCamera.target == m_world.entity_handle(member.index))
        {
            m_world.m_mainCamera = {};
        }
        auto &entry = slots[member.index];
        ++entry.generation;
        entry.instance = a_slot.instance;
    }
    set_visible(a_slot, false);
    if (instance.stop.stop_possible())
    {
        ScopedFlag mutation(m_world.m_isMutating);
        instance.stop.request_stop();
        instance.stop = std::stop_source{std::nostopstate};
    }
    return Result<void>::success();
}

void ObjectPool::bind_references(Slot &a_slot)
{
    auto &storage = *m_world.m_entityStorage;
    const auto bind = [&](EntityHandle &a_reference)
    {
        if (a_reference.world == a_slot.instance.world && a_reference.index < storage.slots.size() &&
            storage.slots[a_reference.index].instance == a_slot.instance)
        {
            a_reference = m_world.entity_handle(a_reference.index);
        }
    };
    auto *cameras = m_world.m_ecs->get_component_pool<CameraComponent>();
    for (const auto &member : a_slot.members)
    {
        auto &entry = storage.slots[member.index];
        storage.parentCount -= entry.parent != EntityHandle{};
        entry.parent = member.parent;
        storage.parentCount += entry.parent != EntityHandle{};
        bind(entry.parent);
        entry.transformSource = World::k_invalidSlot;
        entry.isWorldChanged = false;
        auto *camera = cameras ? cameras->get_component(entry.entity) : nullptr;
        if (camera && camera->m_rail)
        {
            auto &rail = *camera->m_rail;
            bind(rail.spline);
            if (rail.lookAt)
            {
                bind(*rail.lookAt);
            }
        }
    }
}

Result<ObjectLease> ObjectPool::acquire()
{
    auto access = check_access(true);
    if (!access.has_value())
    {
        return Result<ObjectLease>::failure(*access.try_error());
    }
    if (m_available.empty())
    {
        const auto remaining = m_settings.maxCapacity - m_slots.size();
        if (!remaining)
        {
            ++m_exhaustions;
            return Result<ObjectLease>::failure({ErrorCategory::InvalidState, "ObjectPool.exhausted"});
        }
        auto expanded = grow((std::min)(m_settings.growth, remaining));
        if (!expanded.has_value())
        {
            return Result<ObjectLease>::failure(*expanded.try_error());
        }
        ++m_expansions;
    }
    return acquire_ready();
}

Result<ObjectLease> ObjectPool::acquire_ready()
{
    auto access = check_access(false);
    if (!access.has_value())
    {
        return Result<ObjectLease>::failure(*access.try_error());
    }
    // 停止通知から参照の照会はできても、新たな貸出を始めることはできない
    if (m_world.m_phase == World::Phase::Stopping)
    {
        return Result<ObjectLease>::failure({ErrorCategory::InvalidState, "ObjectPool.world_stopping"});
    }
    if (m_available.empty())
    {
        // 更新中の ECS の格納場所を変更しない。返却待ちがあれば次の回収を優先する
        m_needsGrowth = m_slots.size() < m_settings.maxCapacity;
        if (!m_needsGrowth)
        {
            ++m_exhaustions;
        }
        return Result<ObjectLease>::success({});
    }
    const auto index = m_available.back();
    m_available.pop_back();
    auto &slot = m_slots[index];
    slot.state = State::InUse;
    set_visible(slot, true);
    return Result<ObjectLease>::success({index, slot.instance});
}

Result<void> ObjectPool::replenish()
{
    auto access = check_access(true);
    if (!access.has_value())
    {
        return access;
    }
    // 失敗した増設の再試行は利用者が次に要求したときだけ行う
    if (std::exchange(m_needsGrowth, false) && m_available.empty() && m_slots.size() < m_settings.maxCapacity)
    {
        auto expanded = grow((std::min)(m_settings.growth, m_settings.maxCapacity - m_slots.size()));
        if (!expanded.has_value())
        {
            return expanded;
        }
        ++m_expansions;
    }
    return Result<void>::success();
}

std::optional<ObjectLease> ObjectPool::current_lease(SceneInstanceHandle a_instance) const noexcept
{
    if (m_lifetime.expired() || std::this_thread::get_id() != m_world.m_owner || !m_world.live(a_instance))
    {
        return std::nullopt;
    }
    const auto index = m_world.m_instances[a_instance.index].poolSlot;
    if (index >= m_slots.size() || m_slots[index].state != State::InUse || m_slots[index].instance != a_instance)
    {
        return std::nullopt;
    }
    return ObjectLease{index, a_instance};
}

Result<EntityHandle> ObjectPool::root(ObjectLease a_lease) const
{
    auto instance = resolve(a_lease);
    if (!instance.has_value())
    {
        return Result<EntityHandle>::failure(*instance.try_error());
    }
    const auto index = m_slots[a_lease.slot].root;
    return index ? Result<EntityHandle>::success(m_world.entity_handle(*index))
                 : Result<EntityHandle>::failure({ErrorCategory::InvalidArgument, "ObjectPool.single_root"});
}

Result<SceneInstanceHandle> ObjectPool::resolve(ObjectLease a_lease) const
{
    auto access = check_access(false);
    if (!access.has_value())
    {
        return Result<SceneInstanceHandle>::failure(*access.try_error());
    }
    // 同じ Slot 番号でも別のプールなら World、Instance 番号、世代のいずれかが異なる
    if (a_lease.slot >= m_slots.size() || m_slots[a_lease.slot].state != State::InUse ||
        m_slots[a_lease.slot].instance != a_lease.instance || !m_world.live(a_lease.instance))
    {
        return Result<SceneInstanceHandle>::failure({ErrorCategory::InvalidArgument, "ObjectPool.invalid_lease"});
    }
    return Result<SceneInstanceHandle>::success(a_lease.instance);
}

Result<void> ObjectPool::release(ObjectLease a_lease)
{
    auto resolved = resolve(a_lease);
    if (!resolved.has_value())
    {
        return Result<void>::failure(*resolved.try_error());
    }
    if (m_world.m_phase == World::Phase::Stopping)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "ObjectPool.world_stopping"});
    }
    auto &slot = m_slots[a_lease.slot];
    auto parked = retire(slot);
    if (!parked.has_value())
    {
        return parked;
    }
    slot.state = State::Pending;
    m_pending.push_back(a_lease.slot);
    return Result<void>::success();
}

Result<void> ObjectPool::collect_returns()
{
    auto access = check_access(true);
    if (!access.has_value())
    {
        return access;
    }
    if (m_pending.empty())
    {
        return Result<void>::success();
    }
    auto flushed = m_world.flush_pool_returns();
    if (!flushed.has_value())
    {
        return flushed;
    }
    try
    {
        ScopedFlag mutation(m_world.m_isMutating);
        for (const auto index : m_pending)
        {
            auto &slot = m_slots[index];
            for (const auto &member : slot.members)
            {
                const auto entity = m_world.m_entityStorage->slots[member.index].entity;
                member.initial.restore_components(*m_world.m_ecs, entity);
            }
            bind_references(slot);
        }
    }
    catch (...)
    {
        return m_world.fail_exception<void>("ObjectPool.restore_components");
    }
    // 全枠を復元してから公開するため、途中の失敗で半端な状態を貸し出さない
    for (const auto index : m_pending)
    {
        m_slots[index].state = State::Available;
        m_available.push_back(index);
    }
    m_pending.clear();
    return Result<void>::success();
}

Result<ObjectPoolStats> ObjectPool::statistics() const
{
    auto access = check_access(false);
    if (!access.has_value())
    {
        return Result<ObjectPoolStats>::failure(*access.try_error());
    }
    return Result<ObjectPoolStats>::success({m_slots.size(), m_available.size(),
                                             m_slots.size() - m_available.size() - m_pending.size(), m_pending.size(),
                                             m_expansions, m_exhaustions, m_settings.maxCapacity});
}
} // namespace cue

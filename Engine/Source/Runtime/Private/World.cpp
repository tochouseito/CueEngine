#include <Runtime/World.h>

#include <algorithm>
#include <atomic>
#include <exception>
#include <limits>
#include <new>
#include <queue>
#include <unordered_map>
#include <utility>

#include <Foundation/Utf8.h>
#include <Jobs/JobSystem.h>
#include <Memory/MemoryAllocator.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/TransformComponent.h>

namespace cue
{
namespace
{
// Handle の識別子だけを発行し、World 本体や実行状態は Global に保持しない
std::atomic<std::uint64_t> g_nextWorldId{1};

/// @brief Scene / Object ID と名前に使う UTF-8 の小さい所有文字列を検証する
bool valid_text(std::string_view a_text) noexcept
{
    if (a_text.empty() || a_text.size() > 1024 || !is_valid_utf8_text(a_text))
    {
        return false;
    }
    return std::none_of(a_text.begin(), a_text.end(),
                        [](unsigned char a_value) { return a_value < 0x20 || a_value == 0x7f; });
}
} // namespace

Result<void> WorldCommandBuffer::record(command a_command)
{
    try
    {
        m_commands.push_back(std::move(a_command));
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::Fatal, "WorldCommandBuffer.record.exception"});
    }
}

Result<void> WorldCommandBuffer::destroy_entity(EntityHandle a_entity)
{
    return record(DestroyEntity{a_entity});
}

/// @brief System や予約 Command の間だけ借用権限を適用し、例外でも呼び出し元へ戻す
class World::SystemAccessScope final
{
  public:
    /// @brief Access Mask は SystemAdapter が所有し、World の破棄まで有効
    SystemAccessScope(World &a_world, const ComponentAccess *a_access) noexcept
        : m_world(a_world), m_previous(std::exchange(a_world.m_componentAccess, a_access))
    {
    }
    /// @brief 次の Callback や描画用 Snapshot が直前の権限を引き継がないようにする
    ~SystemAccessScope()
    {
        m_world.m_componentAccess = m_previous;
    }
    SystemAccessScope(const SystemAccessScope &) = delete;
    SystemAccessScope &operator=(const SystemAccessScope &) = delete;

  private:
    World &m_world;
    const ComponentAccess *m_previous;
};

/// @brief ECS の実行順序を再利用し、外部へ生の ECS ID / Manager を公開せず WorldSystem を所有する
/// Entity ごとの Finalize は基底の no-op とし、Global Shutdown と混同しない
class World::SystemAdapter final : public ecs::ECSManager::ISystem
{
  public:
    /// @brief System、検証済みの宣言と要求優先度を所有し、World は全 Callback の間借用する
    SystemAdapter(World &a_world, std::unique_ptr<WorldSystem> a_system, std::int32_t a_priority,
                  WorldSystemDesc a_desc, std::optional<ComponentAccess> a_access)
        : m_desc(std::move(a_desc)), m_access(a_access), m_requestedPriority(a_priority), m_world(a_world),
          m_system(std::move(a_system)),
          m_query(m_access ? dynamic_cast<const detail::WorldQuerySystemBase *>(m_system.get()) : nullptr)
    {
    }
    /// @brief Result の失敗を保持して後続を抑制し、ECS の Pipeline は正常復帰させる
    void initialize() override
    {
        if (m_world.m_failure)
        {
            return;
        }
        m_started = true;
        const SystemAccessScope access(m_world, m_access ? &*m_access : nullptr);
        auto result = m_system->initialize(m_world);
        if (!result.has_value())
        {
            m_world.record_failure(*result.try_error());
        }
    }
    /// @brief World が検証した時間を使って System を一度実行する
    void update() override
    {
        if (!m_started || m_world.m_failure)
        {
            return;
        }
        if (m_query && m_world.m_updateJobs)
        {
            // ECS の既存 Pipeline からは区間の先頭だけを起点にし、後続の重複更新を防ぐ
            if (!m_group.empty())
            {
                try
                {
                    auto result = m_world.run_query_group(m_group, *m_world.m_updateJobs);
                    if (!result.has_value())
                    {
                        m_world.record_failure(*result.try_error());
                    }
                }
                catch (...)
                {
                    m_world.record_failure({ErrorCategory::Fatal, "World.query_group.exception"});
                }
            }
            return;
        }
        const SystemAccessScope access(m_world, m_access ? &*m_access : nullptr);
        auto result = m_system->update(m_world, m_world.m_context);
        if (!result.has_value())
        {
            m_world.record_failure(*result.try_error());
        }
    }
    /// @brief 初期化を開始した System を一度だけ停止する。例外後も再実行しない
    void stop()
    {
        if (!m_started || m_stopped)
        {
            return;
        }
        m_stopped = true;
        const SystemAccessScope access(m_world, m_access ? &*m_access : nullptr);
        auto result = m_system->shutdown(m_world);
        if (!result.has_value())
        {
            m_world.record_failure(*result.try_error());
        }
    }

    /// @brief 登録時に複写した実行契約を借用する
    [[nodiscard]] const WorldSystemDesc &desc() const noexcept
    {
        return m_desc;
    }
    /// @brief 登録順と組み合わせて実行順位を決める要求優先度を返す
    [[nodiscard]] std::int32_t requested_priority() const noexcept
    {
        return m_requestedPriority;
    }
    /// @brief 宣言済みの並列 Query がある場合に借用する
    [[nodiscard]] const detail::WorldQuerySystemBase *query() const noexcept
    {
        return m_query;
    }
    /// @brief Job の準備と記録済みコマンドに使う権限を借用する
    [[nodiscard]] const ComponentAccess *access() const noexcept
    {
        return m_access ? &*m_access : nullptr;
    }
    /// @brief 初期化後に固定される、先頭 System が担当する区間を借用する
    void set_query_group(std::span<SystemAdapter *const> a_group) noexcept
    {
        m_group = a_group;
    }

  private:
    const WorldSystemDesc m_desc;
    const std::optional<ComponentAccess> m_access;
    const std::int32_t m_requestedPriority;
    World &m_world;
    std::unique_ptr<WorldSystem> m_system;
    const detail::WorldQuerySystemBase *m_query;
    std::span<SystemAdapter *const> m_group;
    bool m_started = false;
    bool m_stopped = false;
};

Result<std::unique_ptr<World>> World::create()
{
    auto allocator = MemoryAllocator::create();
    if (const auto *error = allocator.try_error())
    {
        return Result<std::unique_ptr<World>>::failure(*error);
    }
    return create(allocator.take_value());
}

Result<std::unique_ptr<World>> World::create(std::unique_ptr<MemoryAllocator> a_allocator)
{
    if (!a_allocator)
    {
        return Result<std::unique_ptr<World>>::failure({ErrorCategory::InvalidArgument, "World.create.allocator"});
    }
    // 識別子が一周して過去の Handle と衝突することを許可しない
    auto id = g_nextWorldId.load(std::memory_order_relaxed);
    while (id != (std::numeric_limits<std::uint64_t>::max)())
    {
        if (g_nextWorldId.compare_exchange_weak(id, id + 1, std::memory_order_relaxed))
        {
            try
            {
                return Result<std::unique_ptr<World>>::success(
                    std::make_unique<World>(ConstructionKey{}, id, std::move(a_allocator)));
            }
            catch (const std::bad_alloc &)
            {
                return Result<std::unique_ptr<World>>::failure({ErrorCategory::PlatformFailure, "World.create.storage"});
            }
            catch (...)
            {
                return Result<std::unique_ptr<World>>::failure({ErrorCategory::Fatal, "World.create.exception"});
            }
        }
    }
    return Result<std::unique_ptr<World>>::failure({ErrorCategory::InvalidState, "World.id_exhausted"});
}

World::World(ConstructionKey, std::uint64_t a_id, std::unique_ptr<MemoryAllocator> a_allocator)
    : m_id(a_id), m_owner(std::this_thread::get_id()), m_allocator(std::move(a_allocator)),
      m_entityStorage(std::in_place, m_allocator->resource()), m_ecs(std::make_unique<ecs::ECSManager>(*m_allocator))
{
}

World::~World()
{
    // 破棄も Owner Thread が前提。Destructor から例外を外へ出さない
    if (std::this_thread::get_id() == m_owner)
    {
        try
        {
            auto stopped = shutdown();
            (void)stopped;
        }
        catch (...)
        {
        }
    }
}

Result<void> World::check_access() const
{
    if (std::this_thread::get_id() != m_owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "World.owner_thread"});
    }
    if (m_isMutating)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "World.storage_reentry"});
    }
    if (m_lifecycle == Lifecycle::Stopped || (m_lifecycle == Lifecycle::Failed && m_phase != Phase::Stopping))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "World.not_available"});
    }
    return Result<void>::success();
}

Result<void> World::check_structure() const
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_isIterating || m_isMutating || (m_phase != Phase::Idle && m_phase != Phase::Committing))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "World.structure_requires_defer"});
    }
    return Result<void>::success();
}

Result<void> World::check_component_access(std::size_t a_type, bool a_isWrite) const
{
    if (a_type >= ecs::Archetype{}.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "World.component_type_capacity"});
    }
    // 書き込み宣言済みの Component は const でも借用できる
    if (m_componentAccess && !m_componentAccess->writes.test(a_type) &&
        (a_isWrite || !m_componentAccess->reads.test(a_type)))
    {
        const char *operation = a_isWrite ? "World.system_write_not_declared" : "World.system_read_not_declared";
        return Result<void>::failure({ErrorCategory::InvalidState, operation, static_cast<std::int64_t>(a_type)});
    }
    return Result<void>::success();
}

bool World::must_defer() const noexcept
{
    return m_isIterating || m_phase == Phase::Initializing || m_phase == Phase::Updating;
}

bool World::live(SceneInstanceHandle a_instance) const noexcept
{
    return m_lifecycle != Lifecycle::Stopped && a_instance.world == m_id && a_instance.index < m_instances.size() &&
           m_instances[a_instance.index].state == SlotState::Live &&
           m_instances[a_instance.index].generation == a_instance.generation;
}

bool World::live(EntityHandle a_entity) const noexcept
{
    if (m_lifecycle == Lifecycle::Stopped || a_entity.world != m_id || a_entity.index >= m_entityStorage->slots.size())
    {
        return false;
    }
    const auto &slot = m_entityStorage->slots[a_entity.index];
    return slot.state == SlotState::Live && slot.generation == a_entity.generation && live(slot.instance);
}

EntityHandle World::entity_handle(std::size_t a_index) const noexcept
{
    return {m_id, static_cast<std::uint32_t>(a_index), m_entityStorage->slots[a_index].generation};
}

std::optional<std::vector<std::size_t>> World::query_slots(const ecs::Archetype &a_required) const
{
    const auto &buckets = std::as_const(*m_ecs).get_arch_to_entities();
    const auto &entityToSlot = m_entityStorage->entityToSlot;
    const auto matches = [&](const ecs::Archetype &a_archetype) { return (a_archetype & a_required) == a_required; };
    // 候補が多いと収集と並べ替えの負荷が大きくなるため、上限を超えた時点で従来の Slot 順へ戻す
    const auto limit = m_entityStorage->slots.size() / 4;
    std::size_t count = 0;
    for (const auto &[archetype, bucket] : buckets)
    {
        if (matches(archetype))
        {
            count += bucket.get_entities().size();
            if (count > limit)
            {
                return std::nullopt;
            }
        }
    }

    std::vector<std::size_t> slots;
    if (count == 0)
    {
        return slots;
    }
    try
    {
        slots.reserve(count);
    }
    catch (const std::bad_alloc &)
    {
        return std::nullopt;
    }
    for (const auto &[archetype, bucket] : buckets)
    {
        if (!matches(archetype))
        {
            continue;
        }
        for (const auto entity : bucket.get_entities())
        {
            if (entity < entityToSlot.size() && entityToSlot[entity] != k_invalidSlot)
            {
                slots.push_back(entityToSlot[entity]);
            }
        }
    }
    // Bucket は削除時に末尾を移動するので、公開 Callback の順序を World Slot に揃える
    std::ranges::sort(slots);
    return slots;
}

Error World::invalid_handle(const char *a_operation)
{
    return {ErrorCategory::InvalidArgument, a_operation};
}

void World::record_failure(Error a_error)
{
    if (!m_failure)
    {
        m_failure = std::move(a_error);
    }
    if (m_phase != Phase::Stopping)
    {
        m_lifecycle = Lifecycle::Failed;
    }
}

Result<SceneInstanceHandle> World::create_scene_instance(std::string_view a_sceneId)
{
    auto access = check_structure();
    if (!access.has_value())
    {
        return Result<SceneInstanceHandle>::failure(*access.try_error());
    }
    if (!valid_text(a_sceneId))
    {
        return Result<SceneInstanceHandle>::failure({ErrorCategory::InvalidArgument, "World.scene_id"});
    }
    try
    {
        ScopedFlag mutation(m_isMutating);
        InstanceSlot instance;
        instance.sceneId = a_sceneId;
        instance.state = SlotState::Live;
        for (std::size_t index = 0; index < m_instances.size(); ++index)
        {
            if (m_instances[index].state != SlotState::Free)
            {
                continue;
            }
            instance.generation = m_instances[index].generation;
            m_instances[index] = std::move(instance);
            return Result<SceneInstanceHandle>::success(
                {m_id, static_cast<std::uint32_t>(index), m_instances[index].generation});
        }
        if (m_instances.size() > (std::numeric_limits<std::uint32_t>::max)())
        {
            return Result<SceneInstanceHandle>::failure({ErrorCategory::InvalidState, "World.instance_capacity"});
        }
        m_instances.push_back(std::move(instance));
        return Result<SceneInstanceHandle>::success({m_id, static_cast<std::uint32_t>(m_instances.size() - 1), 1});
    }
    catch (...)
    {
        return fail_exception<SceneInstanceHandle>("World.create_scene_instance.exception");
    }
}

Result<EntityHandle> World::create_entity(SceneInstanceHandle a_instance, std::string_view a_objectId,
                                          std::string_view a_name)
{
    auto access = check_structure();
    if (!access.has_value())
    {
        return Result<EntityHandle>::failure(*access.try_error());
    }
    if (!live(a_instance))
    {
        return Result<EntityHandle>::failure(invalid_handle("World.create_entity.instance"));
    }
    if (!valid_text(a_objectId) || !valid_text(a_name))
    {
        return Result<EntityHandle>::failure({ErrorCategory::InvalidArgument, "World.object_text"});
    }
    auto &slots = m_entityStorage->slots;
    auto &entityToSlot = m_entityStorage->entityToSlot;
    for (const auto &entry : slots)
    {
        if (entry.state == SlotState::Live && entry.instance == a_instance && entry.objectId == a_objectId)
        {
            return Result<EntityHandle>::failure({ErrorCategory::InvalidArgument, "World.duplicate_object_id"});
        }
    }
    try
    {
        ScopedFlag mutation(m_isMutating);
        std::size_t index = 0;
        while (index < slots.size() && slots[index].state != SlotState::Free)
        {
            ++index;
        }
        if (index > (std::numeric_limits<std::uint32_t>::max)())
        {
            return Result<EntityHandle>::failure({ErrorCategory::InvalidState, "World.entity_capacity"});
        }

        // ECS が ID を消費する前に、公開に必要な両方の配列と文字列を準備する
        const auto ecsId = m_ecs->next_entity_id();
        EntitySlot entity;
        entity.instance = a_instance;
        try
        {
            entity.objectId = a_objectId;
            entity.name = a_name;
            if (ecsId >= entityToSlot.size())
            {
                entityToSlot.resize(static_cast<std::size_t>(ecsId) + 1, k_invalidSlot);
            }
            if (index == slots.size())
            {
                slots.emplace_back();
            }
        }
        catch (const std::bad_alloc &)
        {
            return Result<EntityHandle>::failure({ErrorCategory::PlatformFailure, "World.create_entity.storage"});
        }

        // ECS 内部の例外は部分更新を伴い得るため、従来どおり終端失敗へ変換する
        static_assert(std::is_nothrow_move_assignable_v<EntitySlot>);
        entity.generation = slots[index].generation;
        entity.entity = m_ecs->generate_entity();
        entity.state = SlotState::Live;
        entityToSlot[entity.entity] = index;
        slots[index] = std::move(entity);
        ++m_instances[a_instance.index].entityCount;
        if (m_entityStorage->parentCount != 0)
        {
            m_entityStorage->isHierarchyDirty = true;
        }
        return Result<EntityHandle>::success(entity_handle(index));
    }
    catch (...)
    {
        return fail_exception<EntityHandle>("World.create_entity.exception");
    }
}

void World::erase_entity(EntityHandle a_entity)
{
    if (a_entity.world != m_id || a_entity.index >= m_entityStorage->slots.size())
    {
        return;
    }
    auto &entry = m_entityStorage->slots[a_entity.index];
    if (entry.generation != a_entity.generation ||
        (entry.state != SlotState::Live && entry.state != SlotState::Retiring))
        return;
    if (m_mainCamera == a_entity)
    {
        m_mainCamera = {};
    }
    ScopedFlag mutation(m_isMutating);
    // 実体の破棄中の再入からも非公開とする
    entry.state = SlotState::Retiring;
    m_ecs->remove_entity(entry.entity);

    // Entity 単体の破棄では子をルートに戻す。Instance 全体の破棄では全 Link が順に消える
    auto &storage = *m_entityStorage;
    if (storage.parentCount != 0)
    {
        if (live(entry.instance))
        {
            for (auto &slot : storage.slots)
            {
                if (slot.parent == a_entity)
                {
                    slot.parent = {};
                    --storage.parentCount;
                }
            }
        }
        if (entry.parent != EntityHandle{})
        {
            entry.parent = {};
            --storage.parentCount;
        }
        storage.isHierarchyDirty = true;
    }
    --m_instances[entry.instance.index].entityCount;
    storage.entityToSlot[entry.entity] = k_invalidSlot;
    entry.objectId.clear();
    entry.name.clear();
    entry.instance = {};
    if (entry.generation == (std::numeric_limits<std::uint64_t>::max)())
    {
        entry.state = SlotState::Exhausted;
    }
    else
    {
        ++entry.generation;
        entry.state = SlotState::Free;
    }
}

void World::erase_instance(SceneInstanceHandle a_instance)
{
    if (a_instance.world != m_id || a_instance.index >= m_instances.size())
    {
        return;
    }
    auto &instance = m_instances[a_instance.index];
    if (instance.generation != a_instance.generation ||
        (instance.state != SlotState::Live && instance.state != SlotState::Retiring))
        return;
    ScopedFlag mutation(m_isMutating);
    instance.state = SlotState::Retiring;
    for (std::size_t index = 0; index < m_entityStorage->slots.size(); ++index)
        if (m_entityStorage->slots[index].instance == a_instance)
        {
            erase_entity(entity_handle(index));
        }
    instance.sceneId.clear();
    if (instance.generation == (std::numeric_limits<std::uint64_t>::max)())
    {
        instance.state = SlotState::Exhausted;
    }
    else
    {
        ++instance.generation;
        instance.state = SlotState::Free;
    }
}

Result<void> World::destroy_entity(EntityHandle a_entity)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!live(a_entity))
    {
        return Result<void>::failure(invalid_handle("World.destroy_entity"));
    }
    if (must_defer())
    {
        auto queued = enqueue(WorldCommandBuffer::command{WorldCommandBuffer::DestroyEntity{a_entity}});
        if (queued.has_value())
        {
            m_entityStorage->slots[a_entity.index].state = SlotState::Retiring;
        }
        return queued;
    }
    auto structure = check_structure();
    if (!structure.has_value())
    {
        return structure;
    }
    try
    {
        erase_entity(a_entity);
        return Result<void>::success();
    }
    catch (...)
    {
        return fail_exception<void>("World.destroy_entity.exception");
    }
}

Result<void> World::destroy_scene_instance(SceneInstanceHandle a_instance)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (!live(a_instance))
    {
        return Result<void>::failure(invalid_handle("World.destroy_scene_instance"));
    }
    if (must_defer())
    {
        auto queued = enqueue(WorldCommandBuffer::command{WorldCommandBuffer::DestroyInstance{a_instance}});
        if (queued.has_value())
        {
            m_instances[a_instance.index].state = SlotState::Retiring;
            for (auto &entry : m_entityStorage->slots)
                if (entry.state == SlotState::Live && entry.instance == a_instance)
                {
                    entry.state = SlotState::Retiring;
                }
        }
        return queued;
    }
    auto structure = check_structure();
    if (!structure.has_value())
    {
        return structure;
    }
    try
    {
        erase_instance(a_instance);
        return Result<void>::success();
    }
    catch (...)
    {
        return fail_exception<void>("World.destroy_scene_instance.exception");
    }
}

Result<EntityHandle> World::find(SceneInstanceHandle a_instance, std::string_view a_key, bool a_byName) const
{
    auto access = check_access();
    if (!access.has_value())
    {
        return Result<EntityHandle>::failure(*access.try_error());
    }
    if (!live(a_instance))
    {
        return Result<EntityHandle>::failure(invalid_handle("World.find.instance"));
    }
    if (!valid_text(a_key))
    {
        return Result<EntityHandle>::failure({ErrorCategory::InvalidArgument, "World.find.key"});
    }
    std::optional<EntityHandle> found;
    for (std::size_t index = 0; index < m_entityStorage->slots.size(); ++index)
    {
        const auto &entry = m_entityStorage->slots[index];
        if (entry.state != SlotState::Live || entry.instance != a_instance ||
            (a_byName ? entry.name : entry.objectId) != a_key)
            continue;
        if (found)
        {
            return Result<EntityHandle>::failure({ErrorCategory::InvalidState, "World.find.ambiguous_name"});
        }
        found = entity_handle(index);
    }
    if (!found)
    {
        return Result<EntityHandle>::failure({ErrorCategory::InvalidArgument, "World.find.not_found"});
    }
    return Result<EntityHandle>::success(*found);
}

Result<EntityHandle> World::find_by_id(SceneInstanceHandle a_instance, std::string_view a_objectId) const
{
    return find(a_instance, a_objectId, false);
}

Result<EntityHandle> World::find_by_name(SceneInstanceHandle a_instance, std::string_view a_name) const
{
    return find(a_instance, a_name, true);
}

Result<std::string_view> World::object_id(EntityHandle a_entity) const
{
    auto access = check_access();
    if (!access.has_value())
    {
        return Result<std::string_view>::failure(*access.try_error());
    }
    if (!live(a_entity))
    {
        return Result<std::string_view>::failure(invalid_handle("World.object_id"));
    }
    return Result<std::string_view>::success(m_entityStorage->slots[a_entity.index].objectId);
}

Result<bool> World::has_entities(SceneInstanceHandle a_instance) const
{
    auto access = check_access();
    if (!access.has_value())
    {
        return Result<bool>::failure(*access.try_error());
    }
    if (!live(a_instance))
    {
        return Result<bool>::failure(invalid_handle("World.has_entities.instance"));
    }
    return Result<bool>::success(m_instances[a_instance.index].entityCount != 0);
}

Result<std::vector<EntityHandle>> World::entities(SceneInstanceHandle a_instance) const
{
    auto access = check_access();
    if (!access.has_value())
    {
        return Result<std::vector<EntityHandle>>::failure(*access.try_error());
    }
    if (!live(a_instance))
    {
        return Result<std::vector<EntityHandle>>::failure(invalid_handle("World.entities.instance"));
    }
    try
    {
        std::vector<EntityHandle> result;
        for (std::size_t index = 0; index < m_entityStorage->slots.size(); ++index)
            if (m_entityStorage->slots[index].state == SlotState::Live && m_entityStorage->slots[index].instance == a_instance)
            {
                result.push_back(entity_handle(index));
            }
        return Result<std::vector<EntityHandle>>::success(std::move(result));
    }
    catch (...)
    {
        return Result<std::vector<EntityHandle>>::failure({ErrorCategory::Fatal, "World.entities.exception"});
    }
}

Result<bool> World::is_alive(EntityHandle a_entity) const
{
    if (std::this_thread::get_id() != m_owner)
    {
        return Result<bool>::failure({ErrorCategory::WrongThread, "World.owner_thread"});
    }
    return Result<bool>::success(m_lifecycle != Lifecycle::Failed && live(a_entity));
}

Result<std::vector<EntityHandle>> World::entities() const
{
    auto access = check_access();
    if (!access.has_value())
    {
        return Result<std::vector<EntityHandle>>::failure(*access.try_error());
    }
    try
    {
        std::vector<EntityHandle> result;
        result.reserve(m_entityStorage->slots.size());
        for (std::size_t index = 0; index < m_entityStorage->slots.size(); ++index)
            if (m_entityStorage->slots[index].state == SlotState::Live)
            {
                result.push_back(entity_handle(index));
            }
        return Result<std::vector<EntityHandle>>::success(std::move(result));
    }
    catch (...)
    {
        return Result<std::vector<EntityHandle>>::failure({ErrorCategory::Fatal, "World.entities.exception"});
    }
}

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
    return Result<bool>::success(*camera.try_value() && (*camera.try_value())->is_active() &&
                                *transform.try_value() && (*transform.try_value())->is_active());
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

Result<void> World::add_system(std::unique_ptr<WorldSystem> a_system, std::int32_t a_priority)
{
    auto access = check_structure();
    if (!access.has_value())
    {
        return access;
    }
    if (m_lifecycle != Lifecycle::Created || m_phase != Phase::Idle || !a_system || a_priority < 0 ||
        m_systems.size() >= static_cast<std::size_t>((std::numeric_limits<int>::max)()))
        return Result<void>::failure({ErrorCategory::InvalidArgument, "World.add_system.arguments"});
    try
    {
        ScopedFlag mutation(m_isMutating);
        auto desc = a_system->describe();
        if ((!desc.id.empty() && !valid_text(desc.id)) ||
            (desc.phase != WorldSystemPhase::PreUpdate && desc.phase != WorldSystemPhase::Update &&
             desc.phase != WorldSystemPhase::PostUpdate))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "World.system_description"});
        }
        std::optional<ComponentAccess> accessMask;
        if (desc.access)
        {
            accessMask.emplace();
            const auto fill = [](ecs::Archetype &a_mask, const std::vector<std::size_t> &a_types)
            {
                for (const auto type : a_types)
                {
                    if (type >= a_mask.size())
                    {
                        return false;
                    }
                    a_mask.set(type);
                }
                return true;
            };
            if (!fill(accessMask->reads, desc.access->reads) || !fill(accessMask->writes, desc.access->writes))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "World.component_type_capacity"});
            }
        }
        // ECS に所有を渡した後の World 配列の追加で確保しない
        m_systems.reserve(m_systems.size() + 1);
        auto &adapter = m_ecs->add_system<SystemAdapter>(*this, std::move(a_system), a_priority, std::move(desc),
                                                        accessMask);
        m_systems.push_back(&adapter);
        return Result<void>::success();
    }
    catch (...)
    {
        return fail_exception<void>("World.add_system.exception");
    }
}

Result<void> World::schedule_systems()
{
    auto systems = m_systems;
    std::stable_sort(systems.begin(), systems.end(),
                     [](const auto *a_left, const auto *a_right)
                     {
                         if (a_left->desc().phase != a_right->desc().phase)
                         {
                             return a_left->desc().phase < a_right->desc().phase;
                         }
                         return a_left->requested_priority() < a_right->requested_priority();
                     });

    // 依存関係は全登録の後で解決する。登録順に関わらず System ID を参照できる
    std::unordered_map<std::string_view, std::size_t> byId;
    for (std::size_t index = 0; index < systems.size(); ++index)
    {
        const auto &id = systems[index]->desc().id;
        if (!id.empty() && !byId.emplace(id, index).second)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "World.system_id_duplicate"});
        }
    }

    std::vector<std::vector<std::size_t>> successors(systems.size());
    std::vector<std::size_t> incoming(systems.size());
    for (std::size_t index = 0; index < systems.size(); ++index)
    {
        const auto addEdges = [&](const std::vector<std::string> &a_dependencies, bool a_runBefore) -> Result<void>
        {
            for (const auto &id : a_dependencies)
            {
                const auto peer = byId.find(id);
                if (peer == byId.end())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "World.system_dependency_missing"});
                }
                const auto from = a_runBefore ? index : peer->second;
                const auto to = a_runBefore ? peer->second : index;
                if (systems[from]->desc().phase > systems[to]->desc().phase)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "World.system_dependency_phase"});
                }
                successors[from].push_back(to);
                ++incoming[to];
            }
            return Result<void>::success();
        };
        const auto &desc = systems[index]->desc();
        auto before = addEdges(desc.before, true);
        if (!before.has_value())
        {
            return before;
        }
        auto after = addEdges(desc.after, false);
        if (!after.has_value())
        {
            return after;
        }
    }

    // 実行可能な System からフェーズ・優先度・登録順が最も早いものを選ぶ
    std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> ready;
    for (std::size_t index = 0; index < incoming.size(); ++index)
    {
        if (incoming[index] == 0)
        {
            ready.push(index);
        }
    }
    std::vector<SystemAdapter *> ordered;
    ordered.reserve(systems.size());
    while (!ready.empty())
    {
        const auto index = ready.top();
        ready.pop();
        ordered.push_back(systems[index]);
        for (const auto next : successors[index])
        {
            if (--incoming[next] == 0)
            {
                ready.push(next);
            }
        }
    }
    if (ordered.size() != systems.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "World.system_dependency_cycle"});
    }
    for (std::size_t index = 0; index < ordered.size(); ++index)
    {
        ordered[index]->set_priority(static_cast<int>(index));
    }
    m_systems = std::move(ordered);
    group_query_systems();
    return Result<void>::success();
}

void World::group_query_systems()
{
    const auto hasDependency = [](const WorldSystemDesc &a_desc, const std::string &a_other)
    {
        return !a_other.empty() &&
               (std::ranges::find(a_desc.before, a_other) != a_desc.before.end() ||
                std::ranges::find(a_desc.after, a_other) != a_desc.after.end());
    };
    const auto canShareGroup = [&](const SystemAdapter &a_left, const SystemAdapter &a_right)
    {
        const auto &left = a_left.desc();
        const auto &right = a_right.desc();
        const auto &leftAccess = *a_left.access();
        const auto &rightAccess = *a_right.access();
        return left.phase == right.phase && !hasDependency(left, right.id) && !hasDependency(right, left.id) &&
               (leftAccess.writes & (rightAccess.reads | rightAccess.writes)).none() &&
               (rightAccess.writes & leftAccess.reads).none();
    };

    const std::span<SystemAdapter *const> ordered(m_systems);
    for (std::size_t first = 0; first < ordered.size();)
    {
        auto end = first + 1;
        if (ordered[first]->query())
        {
            // 連続区間を使うため、各辺を区間外に分離すれば推移的な依存も元の順序を維持する
            while (end < ordered.size() && ordered[end]->query())
            {
                const auto candidate = ordered[end];
                const auto prefix = ordered.subspan(first, end - first);
                if (!std::ranges::all_of(prefix, [&](const auto *a_peer) { return canShareGroup(*a_peer, *candidate); }))
                {
                    break;
                }
                ++end;
            }
            ordered[first]->set_query_group(ordered.subspan(first, end - first));
        }
        first = end;
    }
}

Result<void> World::run_query_group(std::span<SystemAdapter *const> a_systems, JobSystem &a_jobs)
{
    struct PreparedQuery final
    {
        const ComponentAccess *access;
        QueryWork work;
        std::vector<WorldCommandBuffer> commands;
    };
    struct Range final
    {
        const QueryWork *work;
        WorldCommandBuffer *commands;
        std::size_t first;
        std::size_t end;
    };

    // World と ECS の照合は Owner だけが行い、Job が動いている間は構造変更を確定しない
    const ScopedFlag iteration(m_isIterating);
    std::vector<PreparedQuery> queries;
    queries.reserve(a_systems.size());
    for (auto *system : a_systems)
    {
        const SystemAccessScope access(*this, system->access());
        auto prepared = system->query()->prepare_query(*this);
        if (!prepared.has_value())
        {
            return Result<void>::failure(*prepared.try_error());
        }
        if (prepared.try_value()->count != 0)
        {
            queries.push_back({system->access(), prepared.take_value(), {}});
        }
    }
    if (queries.empty())
    {
        return Result<void>::success();
    }

    const auto workers = static_cast<std::size_t>(a_jobs.worker_count());
    const auto partitions = std::max(std::size_t{1}, workers / queries.size());
    constexpr std::size_t k_minRows = 64;
    std::vector<Range> ranges;
    for (auto &query : queries)
    {
        const auto count = query.work.count;
        const auto grain = std::max(k_minRows, (count - 1) / partitions + 1);
        query.commands.resize((count - 1) / grain + 1);
        std::size_t first = 0;
        for (auto &commands : query.commands)
        {
            const auto end = first + std::min(grain, count - first);
            ranges.push_back({&query.work, &commands, first, end});
            first = end;
        }
    }

    // 途中の投入や最初の Job が失敗しても、借用先を解放する前に投入済みの Job をすべて回収する
    std::vector<JobHandle> pending;
    const auto limit = std::min(workers, ranges.size());
    pending.reserve(limit);
    std::optional<Error> failure;
    std::exception_ptr exception;
    const auto drain = [&]
    {
        for (const auto &handle : pending)
        {
            try
            {
                auto waited = a_jobs.wait(handle);
                if (!waited.has_value() && !failure)
                {
                    failure.emplace(std::move(*waited.try_error()));
                }
            }
            catch (...)
            {
                if (!exception)
                {
                    exception = std::current_exception();
                }
            }
        }
        pending.clear();
    };
    try
    {
        for (const auto &range : ranges)
        {
            // Job は World を借用せず、固定された Query 範囲と専用バッファを使う
            const auto routine = [range, context = m_context](std::stop_token a_stop)
            {
                return range.work->run(range.first, range.end, context, *range.commands, a_stop);
            };
            auto submitted = a_jobs.submit(routine);
            if (!submitted.has_value() && submitted.try_error()->operation == "JobSystem.submit.full" &&
                !pending.empty())
            {
                drain();
                if (failure || exception)
                {
                    break;
                }
                submitted = a_jobs.submit(routine);
            }
            if (!submitted.has_value())
            {
                drain();
                if (!failure)
                {
                    failure.emplace(std::move(*submitted.try_error()));
                }
                break;
            }
            pending.push_back(submitted.take_value());
            if (pending.size() == limit)
            {
                drain();
                if (failure || exception)
                {
                    break;
                }
            }
        }
    }
    catch (...)
    {
        exception = std::current_exception();
    }
    drain();
    if (exception)
    {
        std::rethrow_exception(exception);
    }
    if (failure)
    {
        return Result<void>::failure(std::move(*failure));
    }

    // System の直列順、各 Query のスロット順で提出し、Worker 完了順による差を作らない
    for (auto &query : queries)
    {
        const SystemAccessScope access(*this, query.access);
        auto deferred = defer_commands(query.commands);
        if (!deferred.has_value())
        {
            return deferred;
        }
    }
    return Result<void>::success();
}

Result<void> World::defer(std::function<Result<void>(World &)> a_command)
{
    if (!a_command)
    {
        auto access = check_access();
        if (!access.has_value())
        {
            return access;
        }
        return Result<void>::failure({ErrorCategory::InvalidArgument, "World.defer.arguments"});
    }
    return enqueue(std::move(a_command));
}

Result<void> World::enqueue(deferredOperation a_operation)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_phase == Phase::Stopping)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "World.defer.arguments"});
    }
    try
    {
        m_commands.push_back({std::move(a_operation), m_componentAccess});
        return Result<void>::success();
    }
    catch (...)
    {
        return fail_exception<void>("World.defer.exception");
    }
}

Result<void> World::defer_commands(std::span<WorldCommandBuffer> a_buffers)
{
    auto access = check_access();
    if (!access.has_value())
    {
        return access;
    }
    if (m_phase == Phase::Stopping)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "World.defer.arguments"});
    }
    try
    {
        auto size = m_commands.size();
        for (const auto &buffer : a_buffers)
        {
            if (buffer.m_commands.size() > m_commands.max_size() - size)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "World.defer_commands.capacity"});
            }
            size += buffer.m_commands.size();
        }
        // 全バッファ分を先に確保し、一部だけを消費する失敗を防ぐ。小さい追加を繰り返す場合も容量に余裕を持つ
        static_assert(std::is_nothrow_move_constructible_v<WorldCommandBuffer::command>);
        if (size > m_commands.capacity())
        {
            const auto capacity = m_commands.capacity();
            const auto growth = capacity + std::min(capacity, m_commands.max_size() - capacity);
            m_commands.reserve(std::max(size, growth));
        }
        for (auto &buffer : a_buffers)
        {
            for (auto &command : buffer.m_commands)
            {
                m_commands.push_back({std::move(command), m_componentAccess});
            }
            buffer.m_commands.clear();
        }
        return Result<void>::success();
    }
    catch (...)
    {
        return Result<void>::failure({ErrorCategory::Fatal, "World.defer_commands.exception"});
    }
}

Result<void> World::defer_commands(WorldCommandBuffer &a_buffer)
{
    return defer_commands(std::span{&a_buffer, 1});
}

Result<void> World::apply_command(const WorldCommandBuffer::command &a_command)
{
    return std::visit(
        [this](const auto &a_value) -> Result<void>
        {
            using commandType = std::remove_cvref_t<decltype(a_value)>;
            if constexpr (std::is_same_v<commandType, WorldCommandBuffer::CreateEntity>)
            {
                // 権限違反や型 ID の範囲外を生成前に検出する
                for (const auto &component : a_value.components)
                {
                    auto permission = check_component_access(component.type(), true);
                    if (!permission.has_value())
                    {
                        return permission;
                    }
                }
                const auto entity = create_entity(a_value.instance, a_value.objectId, a_value.name);
                if (!entity.has_value())
                {
                    return Result<void>::failure(*entity.try_error());
                }
                for (const auto &component : a_value.components)
                {
                    auto added = component.add(*this, *entity.try_value());
                    if (!added.has_value())
                    {
                        return added;
                    }
                }
            }
            else if constexpr (std::is_same_v<commandType, WorldCommandBuffer::DestroyInstance>)
            {
                erase_instance(a_value.instance);
            }
            else
            {
                if (a_value.entity.world != m_id)
                {
                    return Result<void>::failure(invalid_handle("World.command.entity_world"));
                }
                if constexpr (std::is_same_v<commandType, WorldCommandBuffer::DestroyEntity>)
                {
                    // 直接の削除予約で Retiring にした Entity も、世代が同じ場合だけ破棄する
                    erase_entity(a_value.entity);
                }
                else if (live(a_value.entity))
                {
                    return a_value.apply(*this, a_value.entity);
                }
            }
            return Result<void>::success();
        }, a_command);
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
    if (m_phase != Phase::Updating || m_isIterating || m_isMutating)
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

Result<void> World::commit()
{
    const auto previousPhase = m_phase;
    m_phase = Phase::Committing;
    std::size_t count = 0;
    try
    {
        // Command が次の Command を予約しても、走査中の配列を失効させない
        while (!m_commands.empty() && !m_failure)
        {
            std::vector<DeferredCommand> commands;
            commands.swap(m_commands);
            for (auto &command : commands)
            {
                if (++count > 4096)
                {
                    record_failure({ErrorCategory::InvalidState, "World.deferred_limit"});
                    break;
                }
                const SystemAccessScope access(*this, command.access);
                // 既存の Callback と型付きコマンドを同じ FIFO に載せ、予約順を保つ
                auto result = std::visit(
                    [this](auto &a_operation) -> Result<void>
                    {
                        using operationType = std::remove_cvref_t<decltype(a_operation)>;
                        if constexpr (std::is_same_v<operationType, WorldCommandBuffer::command>)
                        {
                            return apply_command(a_operation);
                        }
                        else
                        {
                            return a_operation(*this);
                        }
                    }, command.operation);
                if (!result.has_value())
                {
                    record_failure(*result.try_error());
                }
                if (m_failure)
                {
                    break;
                }
            }
        }
        if (!m_failure)
        {
            auto transforms = synchronize_transforms();
            if (!transforms.has_value())
            {
                record_failure(*transforms.try_error());
            }
        }
    }
    catch (...)
    {
        record_failure({ErrorCategory::Fatal, "World.commit.exception"});
    }
    if (m_failure)
    {
        // 予約の捕捉値を破棄するときも確定中として扱い、停止処理の再入を拒否する
        m_commands.clear();
        m_phase = previousPhase;
        return Result<void>::failure(*m_failure);
    }
    m_phase = previousPhase;
    return Result<void>::success();
}

Result<void> World::initialize()
{
    auto access = check_structure();
    if (!access.has_value())
    {
        return access;
    }
    if (m_phase != Phase::Idle || m_lifecycle != Lifecycle::Created)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "World.initialize.lifecycle"});
    }
    try
    {
        auto scheduled = schedule_systems();
        if (!scheduled.has_value())
        {
            record_failure(*scheduled.try_error());
            return scheduled;
        }
        auto prepared = commit();
        if (!prepared.has_value())
        {
            return prepared;
        }
        m_phase = Phase::Initializing;
        m_ecs->initialize_all_systems();
        auto committed = commit();
        m_phase = Phase::Idle;
        if (!committed.has_value())
        {
            return committed;
        }
        m_lifecycle = Lifecycle::Running;
        return Result<void>::success();
    }
    catch (...)
    {
        m_phase = Phase::Idle;
        return fail_exception<void>("World.initialize.exception");
    }
}

Result<void> World::update(std::chrono::nanoseconds a_deltaTime)
{
    return update_impl(a_deltaTime, nullptr);
}

Result<void> World::update(std::chrono::nanoseconds a_deltaTime, JobSystem &a_jobs)
{
    return update_impl(a_deltaTime, &a_jobs);
}

Result<void> World::update_impl(std::chrono::nanoseconds a_deltaTime, JobSystem *a_jobs)
{
    auto access = check_structure();
    if (!access.has_value())
    {
        return access;
    }
    if (m_phase != Phase::Idle || m_lifecycle != Lifecycle::Running || a_deltaTime.count() < 0 ||
        m_context.tick == (std::numeric_limits<std::uint64_t>::max)())
        return Result<void>::failure({ErrorCategory::InvalidState, "World.update.arguments"});
    if (a_jobs && JobSystem::is_executing_job())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "World.update.job_reentry"});
    }
    try
    {
        auto prepared = commit();
        if (!prepared.has_value())
        {
            return prepared;
        }
        m_context.deltaTime = a_deltaTime;
        ++m_context.tick;
        m_phase = Phase::Updating;
        m_updateJobs = a_jobs && a_jobs->worker_count() ? a_jobs : nullptr;
        m_ecs->update_all_systems({0, std::chrono::duration<float>(a_deltaTime).count()});
        m_updateJobs = nullptr;
        auto committed = commit();
        m_phase = Phase::Idle;
        return committed;
    }
    catch (...)
    {
        m_updateJobs = nullptr;
        m_phase = Phase::Idle;
        return fail_exception<void>("World.update.exception");
    }
}

Result<void> World::shutdown()
{
    if (std::this_thread::get_id() != m_owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "World.owner_thread"});
    }
    if (m_phase != Phase::Idle || m_isIterating || m_isMutating)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "World.shutdown.reentry"});
    }
    if (m_lifecycle == Lifecycle::Stopped)
    {
        return m_failure ? Result<void>::failure(*m_failure) : Result<void>::success();
    }
    m_phase = Phase::Stopping;
    // 失敗した System の後も回収を継続する。Component を読む必要があるため ECS は最後に破棄する
    for (auto it = m_systems.rbegin(); it != m_systems.rend(); ++it)
    {
        try
        {
            (*it)->stop();
        }
        catch (...)
        {
            record_failure({ErrorCategory::Fatal, "World.shutdown.exception"});
        }
    }
    // 回収中の Component / System の Destructor から半破棄の ECS を借用させない
    m_lifecycle = Lifecycle::Stopped;
    m_commands.clear();
    m_systems.clear();
    m_ecs.reset();
    // 空の Container の構築にも確保が発生し得るため、停止では配列をその場で破棄する
    m_entityStorage.reset();
    m_allocator->shutdown();
    m_instances.clear();
    m_phase = Phase::Idle;
    return m_failure ? Result<void>::failure(*m_failure) : Result<void>::success();
}
} // namespace cue

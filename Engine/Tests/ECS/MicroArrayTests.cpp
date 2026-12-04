#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include <ECS/ECSManager.h>
#include <Memory/MemoryAllocator.h>
#include <Memory/MicroArray.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>

namespace
{
struct alignas(64) Item final : cue::ecs::IComponentTag
{
    std::string text;
};

struct TrackedValue final
{
    /// @brief 構築失敗を注入し、すべての成功済み要素が破棄されたか数える
    TrackedValue(int &a_alive, bool a_fails) : alive(a_alive)
    {
        if (a_fails)
        {
            throw std::runtime_error("test constructor");
        }
        ++alive;
    }

    /// @brief 調査用変数は配列より長く生存する
    ~TrackedValue()
    {
        --alive;
    }

    int &alive;
};
} // namespace

namespace cue::ecs
{
template <> struct UsesMicroArray<Item> : std::true_type
{
};
} // namespace cue::ecs

namespace
{
#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            std::fprintf(stderr, "MicroArrayTests:%d: %s\n", __LINE__, #condition);                                     \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

/// @brief ページ境界のコピー、復元、Staging 確定、末尾移動と返却を公開 ECS 経路で確認する
bool verify_component_pool()
{
    auto created = cue::MemoryAllocator::create();
    CHECK(created.has_value());
    auto allocator = created.take_value();
    {
        cue::ecs::ECSManager ecs(*allocator);
        const auto first = ecs.generate_entity();
        auto *address = ecs.add_component<Item>(first);
        CHECK(reinterpret_cast<std::uintptr_t>(address) % alignof(Item) == 0);
        const std::string value(80, 'a');
        address->text = value;
        for (std::size_t index = 1; index < cue::MicroArray<Item>::page_capacity(); ++index)
        {
            ecs.add_component<Item>(ecs.generate_entity())->text = "filler";
        }
        const auto copy = ecs.copy_entity(first);
        CHECK(ecs.get_component<Item>(first) == address);
        CHECK(ecs.get_component<Item>(copy)->text == value);
        CHECK(allocator->statistics().allocatedBytes == 2 * 4096);

        const auto restored = ecs.generate_entity();
        ecs.prefab_add_component<Item>(restored, *ecs.get_component<Item>(first));
        CHECK(ecs.get_component<Item>(restored)->text == value);
        auto staged = ecs.generate_entity();
        ecs.add_system<cue::ecs::ECSManager::System<Item>>(
            [&](cue::ecs::Entity a_entity, const Item &)
            {
                if (a_entity == first)
                {
                    ecs.add_component<Item>(staged)->text = "staged";
                }
            });
        ecs.initialize_all_systems();
        ecs.update_all_systems();
        CHECK(ecs.get_component<Item>(staged)->text == "staged");

        ecs.remove_component<Item>(first);
        CHECK(!ecs.get_component<Item>(first));
        CHECK(ecs.get_component<Item>(staged)->text == "staged");
        CHECK(ecs.get_component<Item>(copy)->text == value);
        CHECK(ecs.get_component<Item>(restored)->text == value);
    }
    CHECK(allocator->statistics().allocatedBytes == 0);
    return true;
}

/// @brief ページ確保失敗で Entity に Component が公開されず、既存値と空きスロットを再利用できることを確認する
bool verify_failed_growth()
{
    auto created = cue::MemoryAllocator::create({.byteLimit = 4096});
    CHECK(created.has_value());
    auto allocator = created.take_value();
    {
        cue::ecs::ECSManager ecs(*allocator);
        std::vector<cue::ecs::Entity> entities;
        for (std::size_t index = 0; index < cue::MicroArray<Item>::page_capacity(); ++index)
        {
            const auto entity = ecs.generate_entity();
            ecs.add_component<Item>(entity)->text = std::to_string(index);
            entities.push_back(entity);
        }
        const auto extra = ecs.generate_entity();
        bool rejected = false;
        try
        {
            ecs.add_component<Item>(extra);
        }
        catch (const cue::Error &a_error)
        {
            rejected = a_error.operation == "MemoryAllocator.capacity";
        }
        CHECK(rejected && !ecs.get_component<Item>(extra));
        CHECK(ecs.get_component<Item>(entities.front())->text == "0");
        const auto last = entities.back();
        ecs.remove_component<Item>(entities.front());
        CHECK(ecs.get_component<Item>(last)->text == std::to_string(entities.size() - 1));
        CHECK(ecs.add_component<Item>(extra)->text.empty());
        CHECK(allocator->statistics().allocatedBytes == 4096);
    }
    CHECK(allocator->statistics().allocatedBytes == 0);
    return true;
}

/// @brief 新しいページでコンストラクタが失敗しても、そのページを再利用できることを確認する
bool verify_failed_construction()
{
    auto created = cue::MemoryAllocator::create({.byteLimit = 8192});
    CHECK(created.has_value());
    auto allocator = created.take_value();
    int alive = 0;
    {
        cue::MicroArray<TrackedValue> values(*allocator);
        constexpr auto k_capacity = cue::MicroArray<TrackedValue>::page_capacity();
        for (std::size_t index = 0; index < k_capacity; ++index)
        {
            values.emplace_back(alive, false);
        }
        const auto *first = &values[0];
        bool rejected = false;
        try
        {
            values.emplace_back(alive, true);
        }
        catch (const std::runtime_error &)
        {
            rejected = true;
        }
        CHECK(rejected && values.size() == k_capacity && alive == static_cast<int>(k_capacity));
        values.emplace_back(alive, false);
        CHECK(&values[0] == first && values.size() == k_capacity + 1);
    }
    CHECK(alive == 0 && allocator->statistics().allocatedBytes == 0);
    return true;
}

/// @brief 実 World の Transform を増設・削除後も従来の Query で読めることを確認する
bool verify_world()
{
    auto created = cue::World::create();
    CHECK(created.has_value());
    auto world = created.take_value();
    auto scene = world->create_scene_instance("PagedTransforms");
    CHECK(scene.has_value());
    constexpr auto k_count = cue::MicroArray<cue::TransformComponent>::page_capacity() * 2 + 1;
    std::vector<cue::EntityHandle> handles;
    cue::TransformComponent *first = nullptr;
    for (std::size_t index = 0; index < k_count; ++index)
    {
        auto entity = world->create_entity(*scene.try_value(), std::to_string(index), "Object");
        CHECK(entity.has_value());
        handles.push_back(*entity.try_value());
        auto component = world->add_component<cue::TransformComponent>(handles.back());
        CHECK(component.has_value());
        if (index == 0)
        {
            first = *component.try_value();
        }
        cue::math::floatTransform local;
        local.position.x = static_cast<float>(index);
        CHECK((*component.try_value())->set_local(local).has_value());
    }
    auto reacquired = world->get_component<cue::TransformComponent>(handles.front());
    CHECK(reacquired.has_value());
    if constexpr (cue::ecs::UsesMicroArray<cue::TransformComponent>::value)
    {
        CHECK(*reacquired.try_value() == first);
    }
    CHECK(world->initialize().has_value());
    CHECK(world->remove_component<cue::TransformComponent>(handles[1]).has_value());
    std::size_t visited = 0;
    auto result = world->for_each<const cue::TransformComponent>(
        [&](cue::EntityHandle a_entity, const cue::TransformComponent &a_transform)
        {
            const std::size_t index = visited == 0 ? 0 : visited + 1;
            ++visited;
            if (index >= handles.size() || a_entity != handles[index] ||
                a_transform.local().position.x != static_cast<float>(index))
            {
                return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "MicroArrayTests.transform"});
            }
            return cue::Result<void>::success();
        });
    CHECK(result.has_value() && visited == k_count - 1);
    return world->shutdown().has_value();
}
} // namespace

/// @brief MicroArray の増設・失敗・回収を ECS と World の通常経路で検証する
int main()
{
    return verify_component_pool() && verify_failed_growth() && verify_failed_construction() && verify_world() ? 0 : 1;
}

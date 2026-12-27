#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

#include <CueRuntime/ManagedCollections.h>
#include <Memory/MemoryBudget.h>

namespace
{
struct InventoryRecord final
{
    std::int32_t quantity = 0;
    cue::ManagedHandle<InventoryRecord> next;

    /// @brief 同じ世代の参照だけが有効であることを調べる
    void trace(const auto &a_mark) const noexcept
    {
        cue::trace_managed(a_mark, next);
    }
};

/// @brief Script の例外境界で失敗の種類を判別できることを確認する
[[nodiscard]] bool collection_error(std::string_view a_operation, const auto &a_run)
{
    try
    {
        a_run();
    }
    catch (const cue::Error &error)
    {
        return error.operation == a_operation;
    }
    return false;
}

/// @brief 複数の型をまたぐ循環、再入、無効化と最終的な Scene 破棄を再現する
[[nodiscard]] bool test_managed_collections()
{
    using item = cue::ManagedHandle<InventoryRecord>;
    using list = cue::ManagedList<item>;
    using array = cue::ManagedArray<cue::ManagedHandle<list>>;
    using table = cue::ManagedDictionary<int, cue::ManagedHandle<array>>;
    using heap = cue::ManagedObjectHeap<InventoryRecord, list, array, table>;
    auto budget = std::make_shared<cue::MemoryBudget>();
    cue::ManagedPageQueue queue;
    queue.begin_update(0);
    {
        heap objects(cue::MemoryAllocatorDesc{.budget = budget});
        cue::ManagedHandle<table> inventory;
        auto roots = [&](const auto &a_mark) noexcept { cue::trace_managed(a_mark, inventory); };
        item stale;
        {
            auto frame = objects.scope(roots);
            inventory = objects.create<table>();
            auto slots = objects.create<array>(1);
            auto entries = objects.create<list>();
            auto weapon = objects.create<InventoryRecord>();
            auto &data = objects.edit(weapon);
            data.quantity = 4;
            data.next = weapon;
            auto copy = data;
            copy.quantity = 5;
            objects.edit(entries).add(weapon);
            objects.edit(slots).set(0, entries);
            objects.edit(inventory).add(1, slots);
            if (copy.quantity != 5 || objects.get(entries).at(0) != weapon || objects.get(weapon).quantity != 4 ||
                !collection_error("Cue.Collection.index", [&] { (void)objects.get(slots).at(1); }) ||
                !collection_error("Cue.Collection.index", [&] { (void)objects.get(entries).at(-1); }) ||
                !collection_error("Cue.Dictionary.key", [&] { (void)objects.get(inventory).at(2); }) ||
                !collection_error("Cue.Dictionary.duplicate", [&] { objects.edit(inventory).add(1, slots); }))
            {
                return false;
            }

            // 無効化が再入しても、最外周が保持するローカル値の世代と内容を保つ
            stale = objects.create<InventoryRecord>();
            objects.edit(stale).next = stale;
            {
                auto nested = objects.scope(roots, true, &queue);
                auto cursor = objects.get(entries).cursor();
                auto pair = objects.get(inventory).cursor();
                objects.edit(entries).set(0, weapon);
                objects.edit(inventory).set(1, slots);
                if (!collection_error("Cue.Collection.modified", [&] { (void)cursor.next(); }) ||
                    !collection_error("Cue.Collection.modified", [&] { (void)pair.has_next(); }))
                {
                    return false;
                }
            }
            if (objects.get(stale).next != stale || objects.count() != 5)
            {
                return false;
            }
        }
        if (objects.count() != 4 || !collection_error("Cue.Object.null", [&] { (void)objects.get(stale); }))
        {
            return false;
        }
        try
        {
            auto frame = objects.scope(roots);
            auto reused = objects.create<InventoryRecord>();
            if (reused == stale || !collection_error("Cue.Object.null", [&] { (void)objects.get(stale); }))
            {
                return false;
            }
            auto slots = objects.get(inventory).at(1);
            auto weapon = objects.get(objects.get(slots).at(0)).at(0);
            if (objects.get(weapon).quantity != 4 || !objects.edit(inventory).remove(1))
            {
                return false;
            }
            throw cue::Error{cue::ErrorCategory::InvalidState, "test.unwind"};
        }
        catch (const cue::Error &error)
        {
            if (error.operation != "test.unwind" || objects.count() != 1)
            {
                return false;
            }
        }
        {
            // 大量破棄時は予算を復帰まで保持し、途中でインスタンスを壊しても待ち列の借用を残さない
            auto disabled = objects.scope(roots, true, &queue);
            for (int i = 0; i < 1024; ++i)
            {
                (void)objects.create<InventoryRecord>();
            }
        }
        if (objects.count() != 1 || !objects.get(inventory).try_add(4, {}))
        {
            return false;
        }
    }
    queue.begin_update(100);
    const auto stats = budget->statistics();
    return stats.allocatedBytes == 0 && stats.pendingBytes == 0 && stats.allocationCount == stats.releaseCount;
}
} // namespace

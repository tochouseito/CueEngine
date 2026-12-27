#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <stop_token>
#include <vector>

#include <CueRuntime/HostServices.h>
#include <CueRuntime/ManagedHeap.h>
#include <CueRuntime/ManagedState.h>
#include <CueRuntime/Reflection.h>
#include <Memory/MemoryAllocator.h>
#include <Memory/MemoryBudget.h>

#include "ManagedCollectionTests.h"

namespace
{
struct Node final
{
    cue::ManagedRef next;

    /// @brief この要素が保持する強参照を列挙する
    void trace(const auto &a_mark) const noexcept
    {
        a_mark(next);
    }
};

struct FailingNode final
{
    /// @brief Slot 内での構築失敗を再現する
    explicit FailingNode(bool a_fail)
    {
        if (a_fail)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "FailingNode"};
        }
    }

    /// @brief 他の値を参照しない
    void trace(const auto &) const noexcept
    {
    }
};

/// @brief 同じ Slot と世代でも所有者が違えば参照を拒否し、同じ場所への再構築でも復活させない
bool test_heap_identity(const cue::MemoryAllocator &a_allocator)
{
    using heap = cue::ManagedHeap<Node>;
    std::optional<heap> first;
    first.emplace(a_allocator);
    const auto initial = first->emplace();
    const auto lifetime = first->lifetime();
    heap second(a_allocator);
    const auto other = second.emplace();
    if (initial.index != other.index || initial.generation != other.generation || first->resolve(other) ||
        second.resolve(initial) || lifetime.expired() || second.collect(std::array{initial}) != 1)
    {
        return false;
    }
    first.emplace(a_allocator);
    const auto fresh = first->emplace();
    return lifetime.expired() && fresh.index == initial.index && fresh.generation == initial.generation &&
           first->resolve(fresh) && !first->resolve(initial) && first->collect(std::array{initial}) == 1;
}

struct Tracked final
{
    unsigned &destroyed;
    cue::ManagedRef next;
    cue::ManagedRef other;

    /// @brief Heap よりも長く生存する破棄回数を借用する
    explicit Tracked(unsigned &a_destroyed) : destroyed(a_destroyed)
    {
    }

    /// @brief 到達しない値と最後まで生き残った値の両方を数える
    ~Tracked() noexcept
    {
        ++destroyed;
    }

    /// @brief 同じ Page 内と別 Page への枝を同時に辿る
    void trace(const auto &a_mark) const noexcept
    {
        a_mark(next);
        a_mark(other);
    }
};

/// @brief 同一 Page の小さい Slot と、走査を終えた別 Page への参照が後から見つかる場合も検証する
bool test_pending_pages(const cue::MemoryAllocator &a_allocator)
{
    using heap = cue::ManagedHeap<Tracked>;
    constexpr auto k_slots = heap::page_capacity();
    unsigned destroyed = 0;
    {
        heap values(a_allocator);
        std::array<cue::ManagedRef, 3 * k_slots> refs{};
        for (auto &ref : refs)
        {
            ref = values.emplace(destroyed);
        }
        const auto root = refs[k_slots - 1];
        values.resolve(root)->next = refs[0];
        values.resolve(root)->other = refs[k_slots];
        values.resolve(refs[0])->next = refs[2 * k_slots];
        values.resolve(refs[2 * k_slots])->next = refs[1];
        values.resolve(refs[k_slots])->next = refs[1];
        values.resolve(refs[1])->next = root;
        // 先頭は直接辿り、同じ Page の高い Slot を保留する。走査中に低い Slot へ新しい枝を追加する
        values.resolve(refs.back())->next = refs[2 * k_slots + 2];
        values.resolve(refs.back())->other = refs[2 * k_slots + 3];
        values.resolve(refs[2 * k_slots + 2])->other = refs.back();
        const std::array roots{refs[k_slots + 1], root, root, refs.back()};
        if (values.collect(roots) != refs.size() - 9 || values.collect(roots) != 0 || destroyed != refs.size() - 9 ||
            !values.resolve(refs[1]) || values.resolve(refs[2]))
        {
            return false;
        }
        values.resolve(root)->next = {};
        if (values.collect(roots) != 2 || values.resolve(refs[0]) || !values.resolve(refs[1]))
        {
            return false;
        }
    }
    return destroyed == 3 * k_slots;
}

/// @brief 最初の構築失敗は予算も戻す。使用中の Page では確保済みの値だけを保持する
bool test_constructor_failure(const cue::MemoryAllocator &a_allocator)
{
    cue::ManagedHeap<FailingNode> heap(a_allocator);
    const auto fails = [&]()
    {
        try
        {
            (void)heap.emplace(true);
            return false;
        }
        catch (const cue::Error &)
        {
            return true;
        }
    };
    if (!fails() || a_allocator.statistics().allocatedBytes != 0)
    {
        return false;
    }
    const auto root = heap.emplace(false);
    auto *object = heap.resolve(root);
    return object && fails() && heap.resolve(root) == object && heap.collect({}) == 1 && fails() &&
           a_allocator.statistics().allocatedBytes == 0;
}

/// @brief 離れた Page の自己参照を残し、途中の Page を返却後に同じ番号で再利用しても古い参照を復活させない
bool test_sparse_pages(const cue::MemoryAllocator &a_allocator)
{
    cue::ManagedHeap<Node> heap(a_allocator);
    const auto first = heap.emplace();
    std::vector<cue::ManagedRef> stale;
    for (int i = 0; i < 4096; ++i)
    {
        const auto ref = heap.emplace();
        heap.resolve(ref)->next = ref;
        stale.push_back(ref);
    }
    const auto last = heap.emplace();
    auto *firstNode = heap.resolve(first);
    auto *lastNode = heap.resolve(last);
    firstNode->next = last;
    lastNode->next = first;
    const std::array roots{first};
    if (heap.collect(roots) != stale.size())
    {
        return false;
    }
    for (int i = 0; i < 64; ++i)
    {
        heap.advance_idle_pages();
    }
    if (a_allocator.statistics().allocationCount != 2 || heap.resolve(first) != firstNode ||
        heap.resolve(last) != lastNode)
    {
        return false;
    }
    for (std::size_t i = 0; i < stale.size(); ++i)
    {
        const auto reused = heap.emplace();
        if (!heap.resolve(reused))
        {
            return false;
        }
    }
    for (const auto &ref : stale)
    {
        if (heap.resolve(ref))
        {
            return false;
        }
    }
    return heap.collect(roots) == stale.size() && heap.collect({}) == 2;
}

/// @brief 予算超過による例外で一時参照だけを回収し、空き Page の返却後は別の Heap も再試行できる
bool test_budget_recovery()
{
    using namespace cue;
    auto budget = std::make_shared<MemoryBudget>();
    if (!budget->set_byte_limit(4096))
    {
        return false;
    }
    {
        ManagedStateHeap first(MemoryAllocatorDesc{.budget = budget});
        ManagedStateHeap second(MemoryAllocatorDesc{.budget = budget});
        std::array<ManagedRef, 1> roots{};
        try
        {
            ManagedStateHeap::Scope callback(first, roots);
            roots[0] = first.create(42.0);
            for (unsigned i = 0; i < 4096; ++i)
            {
                const auto temporary = first.create();
                first.get(temporary).next = temporary;
            }
            return false;
        }
        catch (const Error &error)
        {
            if (error.operation != "MemoryAllocator.budget")
            {
                return false;
            }
        }
        if (first.count() != 1 || first.get(roots[0]).value != 42.0 || budget->statistics().pendingBytes)
        {
            return false;
        }
        // 遭遇した例外で予約枠が残らず、空き Slot を再利用できる
        {
            ManagedStateHeap::Scope outer(first, roots);
            const auto temporary = first.create();
            {
                ManagedStateHeap::Scope nested(first, roots);
                roots[0] = {};
                first.references_changed();
            }
            if (first.count() != 2 || first.get(temporary).value != 0.0)
            {
                return false;
            }
        }
        try
        {
            ManagedStateHeap::Scope callback(second, roots);
            roots[0] = second.create();
            return false;
        }
        catch (const Error &error)
        {
            if (error.operation != "MemoryAllocator.budget")
            {
                return false;
            }
        }
        for (int i = 0; i < 8; ++i)
        {
            ManagedStateHeap::Scope idle(first, roots);
        }
        if (budget->statistics().allocatedBytes || first.count() || second.count())
        {
            return false;
        }
        {
            ManagedStateHeap::Scope callback(second, roots);
            roots[0] = second.create(123.0);
        }
        if (second.count() != 1 || second.get(roots[0]).value != 123.0)
        {
            return false;
        }
    }
    const auto final = budget->statistics();
    return final.rejectionCount == 2 && final.allocatedBytes == 0 && final.pendingBytes == 0 &&
           final.retainedBytes == 0 && final.allocationCount == final.releaseCount;
}
/// @brief 返却枠を全 Heap で共有し、再開、途中破棄、複数回の無効化で同じ Page を二重に返さない
bool test_disabled_heaps()
{
    using namespace cue;
    auto budget = std::make_shared<MemoryBudget>();
    const MemoryAllocatorDesc desc{.budget = budget};
    ManagedPageQueue queue;
    std::array<std::unique_ptr<ManagedStateHeap>, 4> heaps;
    std::array<std::array<ManagedRef, 1>, 4> roots{};
    queue.begin_update(1);
    for (std::size_t i = 0; i < heaps.size(); ++i)
    {
        auto &heap = heaps[i];
        heap = std::make_unique<ManagedStateHeap>(desc);
        ManagedStateHeap::Scope outer(*heap, roots[i]);
        roots[i].front() = heap->create(42.0);
        // 無効化中に生まれた循環も同じ更新で回収する。外側にいる間は一時値を保持する
        {
            ManagedStateHeap::Scope disabled(*heap, roots[i], true, &queue);
            for (std::size_t n = 0; n < 2 * ManagedHeap<ManagedState>::page_capacity(); ++n)
            {
                const auto ref = heap->create();
                heap->get(ref).other = ref;
            }
        }
        if (heap->count() != 2 * ManagedHeap<ManagedState>::page_capacity() + 1)
        {
            return false;
        }
    }
    // 各 Heap の生存 Page は 1 枚、空きは 2 枚。共有枠で合計 1 枚だけを返却済み
    if (budget->statistics().allocatedBytes != 11 * 4096 || heaps.front()->count() != 1)
    {
        return false;
    }
    heaps[1].reset();
    {
        // 同じ Heap を返却待ちから外して使い直す。再無効化時は末尾に戻す
        ManagedStateHeap::Scope active(*heaps[3], roots[3]);
        for (std::size_t i = 0; i < 2 * ManagedHeap<ManagedState>::page_capacity(); ++i)
        {
            (void)heaps[3]->create();
        }
    }
    if (budget->statistics().allocatedBytes != 8 * 4096)
    {
        return false;
    }
    {
        ManagedStateHeap::Scope disabled(*heaps[3], roots[3], true, &queue);
    }
    queue.begin_update(2);
    if (budget->statistics().allocatedBytes != 6 * 4096 || heaps[3]->get(roots[3].front()).value != 42.0)
    {
        return false;
    }
    queue.begin_update(3);
    if (budget->statistics().allocatedBytes != 3 * 4096)
    {
        return false;
    }
    heaps = {};
    queue.begin_update(1);
    const auto stats = budget->statistics();
    return !stats.allocatedBytes && !stats.pendingBytes && stats.allocationCount == stats.releaseCount;
}
} // namespace

/// @brief Engine なしで同期実行、ページ境界、循環参照、世代の失効と回収を確認する
int main()
{
    cue::RuntimeServices services;
    bool executed = false;
    const auto run = services.execute(
        [&](std::stop_token)
        {
            executed = true;
            return cue::Result<void>::success();
        });
    if (!run.has_value() || !executed || services.execute({}).has_value())
    {
        return 1;
    }
    auto created = cue::MemoryAllocator::create();
    if (!created.has_value())
    {
        return 2;
    }
    auto allocator = created.take_value();
    cue::ManagedRef stale;
    std::weak_ptr<const void> lifetime;
    {
        cue::ManagedHeap<Node> heap(*allocator);
        lifetime = heap.lifetime();
        stale = heap.emplace();
        const std::array roots{stale};
        auto last = stale;
        for (std::size_t index = 0; index < 10000; ++index)
        {
            const auto next = heap.emplace();
            heap.resolve(last)->next = next;
            last = next;
        }
        heap.resolve(last)->next = stale;
        if (heap.collect(roots) != 0 || heap.collect({}) != 10001 || heap.resolve(stale))
        {
            return 3;
        }
        const auto reused = heap.emplace();
        if (reused.index != last.index || heap.resolve(last) || !heap.resolve(reused))
        {
            return 4;
        }
    }
    cue::ManagedHeap<Node> other(*allocator);
    if (other.resolve(stale) || !lifetime.expired() || allocator->statistics().allocatedBytes != 0)
    {
        return 5;
    }
    if (!test_sparse_pages(*allocator) || allocator->statistics().allocatedBytes != 0)
    {
        return 6;
    }
    if (!test_budget_recovery())
    {
        return 7;
    }
    if (!test_constructor_failure(*allocator))
    {
        return 8;
    }
    if (!test_disabled_heaps())
    {
        return 9;
    }
    if (!test_heap_identity(*allocator))
    {
        return 10;
    }
    if (!test_pending_pages(*allocator) || allocator->statistics().allocatedBytes != 0)
    {
        return 11;
    }
    if (!test_managed_collections())
    {
        return 12;
    }
    return 0;
}

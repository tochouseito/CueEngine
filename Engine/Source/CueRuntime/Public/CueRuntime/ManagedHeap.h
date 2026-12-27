#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include <Memory/MicroArray.h>

namespace cue
{
namespace detail
{
/// @brief Module 内の全要素型で一意な番号を発行する。識別子を使い切っても失効済みの番号は再発行しない
[[nodiscard]] inline std::uint64_t next_heap_id()
{
    static std::atomic<std::uint64_t> next{1};
    auto id = next.load(std::memory_order_relaxed);
    while (id != (std::numeric_limits<std::uint64_t>::max)())
    {
        if (next.compare_exchange_weak(id, id + 1, std::memory_order_relaxed))
        {
            return id;
        }
    }
    throw Error{ErrorCategory::InvalidState, "ManagedHeap.identity"};
}
} // namespace detail

/// @brief 同じ Module の同じ Heap 内だけで解決する値。DLL 境界・永続データへ持ち出さない
struct ManagedRef final
{
    std::uint64_t owner = 0;
    std::size_t index = 0;
    std::uint64_t generation = 0;
};

/// @brief Script の型ごとに同じページを使う非移動式の到達可能性による回収
/// Owner Thread 専用。Allocator を破棄まで借用する。構築・破棄・収集中の同じ Heap への再入は禁止する
/// 各 Page 内の空き Slot を再利用し、使われなくなった Page は生存値を移動せずに返す
template <typename T> class ManagedHeap final
{
    static_assert(std::is_nothrow_destructible_v<T>);
    static constexpr auto k_end = (std::numeric_limits<std::size_t>::max)();

    struct Slot final
    {
        std::uint64_t generation;
        T value;

        /// @brief 値の構築が完了するまで使用中のビットを立てない
        template <typename... Args>
        explicit Slot(std::uint64_t a_generation,
                      Args &&...a_args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
            : generation(a_generation), value(std::forward<Args>(a_args)...)
        {
        }
    };

    using storage = detail::MicroPage<Slot>;
    // 1 Page の生存・到達状態をそれぞれ 1 ワードで表す
    static constexpr auto k_capacity = (std::min)(std::size_t{64}, storage::k_capacity);
    static constexpr std::uint64_t k_full = ~std::uint64_t{0} >> (64 - k_capacity);
    // 大量破棄の直後に再生成する場合の再確保と、一度の Page 返却による長い停止を避ける
    static constexpr std::uint64_t k_idleCallbacks = 3;
    static constexpr unsigned k_returnLimit = 8;

    struct Page final
    {
        PageLease lease;
        std::byte *data = nullptr;
        std::uint64_t used = 0;
        std::uint64_t marked = 0;
        // 探索中だけ未走査の Slot をビットで持ち、値ごとの連結用ポインターを省く
        std::uint64_t pending = 0;
        std::size_t nextPending = k_end;
        std::size_t next = k_end;
        std::size_t nextFree = k_end;
        std::uint64_t idleSince = 0;
        unsigned preferred = 0;

        /// @brief 使用中の Slot を Page 返却まで借用する
        [[nodiscard]] Slot *slot(std::size_t a_index) const noexcept
        {
            return std::launder(storage::address(data, a_index));
        }

        /// @brief 対象ビットだけを辿り、空の領域の読み出しと未構築の値の破棄を避ける
        void destroy(std::uint64_t a_dead) noexcept
        {
            if constexpr (std::is_trivially_destructible_v<Slot>)
            {
                // 個別に解放する資源がない場合も、次に再利用する位置は逐次破棄と同じにする
                if (a_dead)
                {
                    preferred = static_cast<unsigned>(std::bit_width(a_dead) - 1);
                }
                return;
            }
            while (a_dead)
            {
                preferred = std::countr_zero(a_dead);
                std::destroy_at(slot(preferred));
                a_dead &= a_dead - 1;
            }
        }
    };

  public:
    /// @brief 同じアドレスに再構築されても番号で区別する。Page は Heap 自身が再利用する
    explicit ManagedHeap(const MemoryAllocator &a_allocator) : m_pool(storage::create_pool(a_allocator, 0))
    {
        // 再利用は Heap の待機キューで行い、返却時は別 Heap でもすぐに同じ予算を使えるようにする
    }

    /// @brief 到達可能なまま Scene が破棄された場合も全ての値を破棄してから Page を返す
    ~ManagedHeap()
    {
        for (auto &page : m_pages)
        {
            page.destroy(page.used);
        }
    }
    ManagedHeap(const ManagedHeap &) = delete;
    ManagedHeap &operator=(const ManagedHeap &) = delete;

    /// @brief Heap の破棄を監視する場合だけ弱参照を発行する。個々の Slot の生存は resolve で確認する
    [[nodiscard]] std::weak_ptr<const void> lifetime()
    {
        if (!m_lifetime)
        {
            m_lifetime = std::make_shared<int>(0);
        }
        return m_lifetime;
    }

    /// @brief 1 Page 内の要素上限を返す
    [[nodiscard]] static constexpr std::size_t page_capacity() noexcept
    {
        return k_capacity;
    }

    /// @brief Page を返却しても世代を巻き戻さない。例外時は既存の参照と空き領域を維持する
    template <typename... Args> [[nodiscard]] ManagedRef emplace(Args &&...a_args)
    {
        if (m_generation == (std::numeric_limits<std::uint64_t>::max)())
        {
            throw Error{ErrorCategory::InvalidState, "ManagedHeap.generation"};
        }
        if (m_free == k_end)
        {
            acquire_page();
        }
        const auto index = m_free;
        auto &page = m_pages[index];
        const auto local = page.preferred;
        try
        {
            std::construct_at(storage::address(page.data, local), m_generation + 1, std::forward<Args>(a_args)...);
        }
        catch (...)
        {
            if (!page.used)
            {
                // 最初の Slot で失敗した Page は acquire_page が直前に先頭へ接続した唯一の空き Page
                m_first = page.next;
                m_free = k_end;
                release_page(index);
            }
            throw;
        }
        ++m_generation;
        page.used |= std::uint64_t{1} << local;
        if (page.used == k_full)
        {
            m_free = page.nextFree;
        }
        else
        {
            page.preferred = std::countr_zero(~page.used);
        }
        return {m_identity, index * k_capacity + local, m_generation};
    }

    /// @brief 次の回収まで借用する。別の Heap、回収済み、再利用済みの参照は空になる
    [[nodiscard]] T *resolve(const ManagedRef &a_reference) noexcept
    {
        auto *slot = find_slot(a_reference);
        return slot ? &slot->value : nullptr;
    }

    /// @brief 呼出側の Root と、各値の trace が列挙する参照から到達できない値を破棄する
    /// trace は例外を投げず、受け取った関数を呼出中だけ利用する。循環参照でも再帰や追加確保はしない
    [[nodiscard]] std::size_t collect(std::span<const ManagedRef> a_roots, bool a_advanceIdle = true) noexcept
    {
        return collect_traced(
            [a_roots](const auto &a_mark) noexcept
            {
                for (const auto &root : a_roots)
                {
                    a_mark(root);
                }
            },
            a_advanceIdle);
    }

    /// @brief 配列以外のルートもフィールドから直接列挙する。マーク用の一時配列を作らない
    template <typename Roots>
    [[nodiscard]] std::size_t collect_traced(const Roots &a_roots, bool a_advanceIdle = true) noexcept
    {
        // 一本の参照鎖では次の値を直接辿り、同時に見つかった二つ目以降の枝だけを Page に積む
        Slot *next = nullptr;
        std::size_t pending = k_end;
        const auto mark = [&](const ManagedRef &a_reference) noexcept
        {
            auto *slot = find_slot(a_reference);
            if (!slot)
            {
                return;
            }
            const auto index = a_reference.index / k_capacity;
            auto &page = m_pages[index];
            const auto bit = std::uint64_t{1} << (a_reference.index % k_capacity);
            if (!(page.marked & bit))
            {
                page.marked |= bit;
                if (!next)
                {
                    next = slot;
                    return;
                }
                if (!page.pending)
                {
                    page.nextPending = pending;
                    pending = index;
                }
                page.pending |= bit;
            }
        };
        static_assert(noexcept(std::declval<const T &>().trace(mark)));
        static_assert(noexcept(a_roots(mark)));
        a_roots(mark);
        while (next || pending != k_end)
        {
            if (next)
            {
                std::as_const(std::exchange(next, nullptr)->value).trace(mark);
                continue;
            }
            // 同じ Page 上の参照はそのまま処理する。別 Page への参照は残りのリストに積む
            const auto index = pending;
            auto &page = m_pages[index];
            pending = page.nextPending;
            while (page.pending)
            {
                const auto local = std::countr_zero(page.pending);
                std::as_const(page.slot(local)->value).trace(mark);
                page.pending &= ~(std::uint64_t{1} << local);
            }
        }

        // Page の番号は参照に含まれるため固定し、返却済みの Page は連結から外す
        std::size_t reclaimed = 0;
        m_free = k_end;
        auto *link = &m_first;
        while (*link != k_end)
        {
            const auto index = *link;
            auto &page = m_pages[index];
            const auto dead = page.used & ~page.marked;
            page.destroy(dead);
            reclaimed += std::popcount(dead);
            page.used = page.marked;
            page.marked = 0;
            if (!page.used)
            {
                // 次の走査から除外する。再使用しない場合だけ、古い順に少しずつ Pool へ返す
                *link = page.next;
                page.next = k_end;
                page.idleSince = m_epoch;
                if (m_idle == k_end)
                {
                    m_idle = index;
                }
                else
                {
                    m_pages[m_tail].next = index;
                }
                m_tail = index;
                continue;
            }
            if (page.used != k_full)
            {
                page.nextFree = m_free;
                m_free = index;
            }
            link = &page.next;
        }
        if (a_advanceIdle)
        {
            advance_idle_pages();
        }
        return reclaimed;
    }

    /// @brief 参照変更のないコールバックでも空き Page だけを処理する。生存値の走査も移動もしない
    void advance_idle_pages() noexcept
    {
        ++m_epoch;
        for (unsigned i = 0; i < k_returnLimit && m_idle != k_end; ++i)
        {
            auto &page = m_pages[m_idle];
            if (m_epoch - page.idleSince < k_idleCallbacks)
            {
                break;
            }
            release_page(std::exchange(m_idle, page.next));
        }
    }

    /// @brief 空の Page を枠の範囲で返す。未返却分は確保量に含まれ、次の確保でも再利用できる
    [[nodiscard]] bool return_idle_pages(std::size_t &a_remaining) noexcept
    {
        while (m_idle != k_end && a_remaining)
        {
            release_page(std::exchange(m_idle, m_pages[m_idle].next));
            --a_remaining;
        }
        return m_idle != k_end;
    }

  private:
    /// @brief 列から取り外した空の Page を返却し、次回の確保で管理表の同じ番号を再利用する
    void release_page(std::size_t a_index) noexcept
    {
        auto &page = m_pages[a_index];
        page.lease.reset();
        page.data = nullptr;
        page.next = m_unused;
        m_unused = a_index;
    }

    /// @brief 所有元と世代に加え、Page の返却前に使用中だった位置への参照も検査する
    [[nodiscard]] Slot *find_slot(const ManagedRef &a_reference) noexcept
    {
        const auto index = a_reference.index / k_capacity;
        if (!a_reference.generation || index >= m_pages.size() || a_reference.owner != m_identity)
        {
            return nullptr;
        }
        const auto local = a_reference.index % k_capacity;
        auto &page = m_pages[index];
        if (!(page.used & (std::uint64_t{1} << local)))
        {
            return nullptr;
        }
        auto *slot = page.slot(local);
        return slot->generation == a_reference.generation ? slot : nullptr;
    }

    /// @brief 返却待ちがあれば先に使う。追加確保に失敗しても使用中・空きの連結を変更しない
    void acquire_page()
    {
        if (m_idle != k_end)
        {
            m_free = m_idle;
            m_idle = m_pages[m_idle].next;
        }
        else
        {
            m_free = acquire_storage();
        }
        auto &page = m_pages[m_free];
        page.next = m_first;
        page.nextFree = k_end;
        m_first = m_free;
    }

    /// @brief 未使用の Page 番号を再利用し、番号が足りない時だけ管理表を拡張する
    [[nodiscard]] std::size_t acquire_storage()
    {
        auto lease = m_pool->acquire();
        if (!lease.has_value())
        {
            throw *lease.try_error();
        }
        const auto index = m_unused == k_end ? m_pages.size() : m_unused;
        if (m_unused == k_end)
        {
            m_pages.emplace_back();
        }
        else
        {
            m_unused = m_pages[index].next;
        }
        auto &page = m_pages[index];
        page.lease = lease.take_value();
        page.data = page.lease.bytes().data();
        return index;
    }

    const std::uint64_t m_identity = detail::next_heap_id();
    std::shared_ptr<const void> m_lifetime;
    std::unique_ptr<PagePool> m_pool;
    std::vector<Page> m_pages;
    std::uint64_t m_generation = 0;
    std::uint64_t m_epoch = 0;
    // 使用中の Page と、そのうち未使用 Slot のある Page
    std::size_t m_first = k_end;
    std::size_t m_free = k_end;
    // 返却待ちの先頭・末尾と、既に返却した Page 番号の先頭
    std::size_t m_idle = k_end;
    std::size_t m_tail = k_end;
    std::size_t m_unused = k_end;
};
} // namespace cue

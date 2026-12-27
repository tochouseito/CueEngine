#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

#include <CueRuntime/ManagedHeap.h>
#include <CueRuntime/ManagedPageQueue.h>
#include <Memory/MemoryAllocator.h>

namespace cue
{
/// @brief 参照型の保持・回収と返却予算をインスタンス単位で管理する。Owner Thread 専用
template <typename T> class ManagedCallbackHeap : private ManagedPageQueue::Source
{
  public:
    /// @brief 既定は独立した予算。共有予算を渡した場合は他の Heap と合算して Page の上限を検査する
    ManagedCallbackHeap() : ManagedCallbackHeap(MemoryAllocatorDesc{})
    {
    }

    /// @brief Owner Thread 上で生成し、最後の Page 返却まで予算を保持する
    explicit ManagedCallbackHeap(MemoryAllocatorDesc a_desc) : m_allocator(create_allocator(std::move(a_desc)))
    {
    }

    /// @brief 最も外側のコールバックを抜けた時点で到達不能になった値を回収する
    template <typename Roots> class Callback final
    {
      public:
        /// @brief フィールドの配列を借用し、終了時の参照先をルートとして用いる
        /// 無効化時のみ同じ Module のキューを最外周の終了まで借用する。単体利用では同期で返す
        Callback(ManagedCallbackHeap &a_owner, Roots a_roots, bool a_isDisabling = false,
                 ManagedPageQueue *a_queue = nullptr) noexcept
            : m_owner(a_owner), m_roots(std::move(a_roots))
        {
            if (m_owner.m_depth++ == 0)
            {
                m_owner.cancel_return();
            }
            if (a_isDisabling)
            {
                m_owner.m_trimPending = true;
                m_owner.m_queue = a_queue;
            }
        }

        Callback(const Callback &) = delete;
        Callback &operator=(const Callback &) = delete;

        /// @brief 再入中は外側のローカル変数が必要なので、後続の最外周の終了まで待つ
        ~Callback() noexcept
        {
            if (--m_owner.m_depth != 0)
            {
                return;
            }
            if (m_owner.m_pending)
            {
                m_owner.m_live -= m_owner.m_heap.collect_traced(
                    [this](const auto &a_mark) noexcept
                    {
                        if constexpr (std::is_same_v<Roots, std::span<const ManagedRef>>)
                        {
                            for (const auto &root : m_roots)
                            {
                                a_mark(root);
                            }
                        }
                        else
                        {
                            static_assert(noexcept(m_roots(a_mark)));
                            m_roots(a_mark);
                        }
                    },
                    !m_owner.m_trimPending);
                m_owner.m_pending = false;
            }
            else if (!m_owner.m_trimPending)
            {
                m_owner.m_heap.advance_idle_pages();
            }
            // 無効化がネストしたときも、外側のローカル変数が使い終わるまで待ってから予算を返す
            if (m_owner.m_trimPending)
            {
                if (auto *queue = std::exchange(m_owner.m_queue, nullptr))
                {
                    queue->schedule(m_owner);
                }
                else
                {
                    auto remaining = (std::numeric_limits<std::size_t>::max)();
                    (void)m_owner.return_pages(remaining);
                }
                m_owner.m_trimPending = false;
            }
        }

      private:
        ManagedCallbackHeap &m_owner;
        Roots m_roots;
    };

  protected:
    /// @brief 確保できた後にだけ個数を更新する。ローカルのみの値も次の境界で回収する
    template <typename... Args> [[nodiscard]] ManagedRef allocate(Args &&...a_args)
    {
        auto reference = m_heap.emplace(std::forward<Args>(a_args)...);
        ++m_live;
        m_pending = true;
        return reference;
    }

  public:
    /// @brief 参照更新を通知する。値だけの変更ではヒープを走査しない
    void references_changed() noexcept
    {
        m_pending = true;
    }

    /// @brief 未解放の個数を返す。このコールバックで切断したものも回収前は含める
    [[nodiscard]] std::uint64_t count() const noexcept
    {
        return m_live;
    }

    /// @brief 共有プール外を含め、同じインスタンスが所有する Allocator の累計確保量を返す
    [[nodiscard]] std::size_t total_allocated_bytes() const noexcept
    {
        return m_allocator->total_allocated_bytes();
    }

    /// @brief 外側からインスタンスの Heap の生存期間だけを監視する
    [[nodiscard]] std::weak_ptr<const void> lifetime()
    {
        return m_heap.lifetime();
    }

    /// @brief 同じヒープの有効な参照同士、または null 同士なら一致する
    [[nodiscard]] bool same(const ManagedRef &a_left, const ManagedRef &a_right) noexcept
    {
        return m_heap.resolve(a_left) == m_heap.resolve(a_right);
    }

  private:
    /// @brief 無効化済みの Heap の空き Page だけを処理する。生存中のフィールドには触れない
    [[nodiscard]] bool return_pages(std::size_t &a_remaining) noexcept override
    {
        return m_heap.return_idle_pages(a_remaining);
    }

    /// @brief ヒープより先にアロケーターを作る。生成失敗は Script の生成境界へ伝える
    [[nodiscard]] static std::unique_ptr<MemoryAllocator> create_allocator(MemoryAllocatorDesc a_desc)
    {
        auto allocator = MemoryAllocator::create(std::move(a_desc));
        if (!allocator.has_value())
        {
            throw *allocator.try_error();
        }
        return allocator.take_value();
    }

  protected:
    std::unique_ptr<MemoryAllocator> m_allocator;
    ManagedHeap<T> m_heap{*m_allocator};

  private:
    std::size_t m_depth = 0;
    std::size_t m_live = 0;
    bool m_pending = false;
    bool m_trimPending = false;
    ManagedPageQueue *m_queue = nullptr;
};
} // namespace cue

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <utility>

#include <CueRuntime/ManagedHeap.h>
#include <CueRuntime/ManagedPageQueue.h>
#include <Memory/MemoryAllocator.h>

namespace cue
{
/// @brief Script が同じインスタンス内で共有できる値と二つの強参照
struct ManagedState final
{
    double value = 0.0;
    ManagedRef next;
    ManagedRef other;

    /// @brief 自身が保持する強参照を列挙する
    void trace(const auto &a_mark) const noexcept
    {
        a_mark(next);
        a_mark(other);
    }
};

/// @brief State を使うインスタンスだけが所有する。別インスタンスへの参照の受け渡しは禁止する
class ManagedStateHeap final : private ManagedPageQueue::Source
{
  public:
    /// @brief 既定は独立した予算。共有予算を渡した場合は他の Heap と合算して Page の上限を検査する
    ManagedStateHeap() : ManagedStateHeap(MemoryAllocatorDesc{})
    {
    }

    /// @brief Owner Thread 上で生成し、最後の Page 返却まで予算を保持する
    explicit ManagedStateHeap(MemoryAllocatorDesc a_desc) : m_allocator(create_allocator(std::move(a_desc)))
    {
    }

    /// @brief 最も外側のコールバックを抜けた時点で到達不能になった State を回収する
    class Scope final
    {
      public:
        /// @brief フィールドの配列を借用し、終了時の参照先をルートとして用いる
        /// 無効化時のみ同じ Module のキューを最外周の終了まで借用する。単体利用では同期で返す
        Scope(ManagedStateHeap &a_owner, std::span<const ManagedRef> a_roots, bool a_isDisabling = false,
              ManagedPageQueue *a_queue = nullptr) noexcept
            : m_owner(a_owner), m_roots(a_roots)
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

        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;

        /// @brief 再入中は外側のローカル変数が必要なので、後続の最外周の終了まで待つ
        ~Scope() noexcept
        {
            if (--m_owner.m_depth != 0)
            {
                return;
            }
            if (m_owner.m_pending)
            {
                m_owner.m_live -= m_owner.m_heap.collect(m_roots, !m_owner.m_trimPending);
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
        ManagedStateHeap &m_owner;
        std::span<const ManagedRef> m_roots;
    };

    /// @brief 確保できた後にだけ個数を更新する。ローカルのみの値も次の境界で回収する
    [[nodiscard]] ManagedRef create(double a_value = 0.0)
    {
        auto reference = m_heap.emplace(a_value);
        ++m_live;
        m_pending = true;
        return reference;
    }

    /// @brief 参照更新を通知する。値だけの変更ではヒープを走査しない
    void references_changed() noexcept
    {
        m_pending = true;
    }

    /// @brief コールバック中のみ実体を借用する。null または世代違いを明示的な失敗に変える
    [[nodiscard]] ManagedState &get(const ManagedRef &a_reference)
    {
        auto *state = m_heap.resolve(a_reference);
        if (!state)
        {
            throw Error{ErrorCategory::InvalidState, "Cue.State.null"};
        }
        return *state;
    }

    /// @brief 未解放の個数を返す。このコールバックで切断したものも回収前は含める
    [[nodiscard]] std::uint64_t count() const noexcept
    {
        return m_live;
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

    std::unique_ptr<MemoryAllocator> m_allocator;
    ManagedHeap<ManagedState> m_heap{*m_allocator};
    std::size_t m_depth = 0;
    std::size_t m_live = 0;
    bool m_pending = false;
    bool m_trimPending = false;
    ManagedPageQueue *m_queue = nullptr;
};
} // namespace cue

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <limits>

namespace cue
{
/// @brief 同一 Module の無効化で空いた Page の返却枠を共有する。Owner Thread 専用、更新中の再入は禁止
/// 値の破棄と生存判定は各 Heap の責務。キューは Heap を借用し、登録・解除・返却で確保しない
class ManagedPageQueue final
{
  public:
    /// @brief 返却待ちの所有者。破棄時にはキューの順番に関係なく自動的に登録を外す
    class Source
    {
        friend class ManagedPageQueue;

      protected:
        /// @brief 他の Heap の待機状態は複製しない
        Source() = default;
        Source(const Source &) = delete;
        Source &operator=(const Source &) = delete;

        /// @brief 先に Heap が破棄されたときにキューから参照されないようにする
        ~Source()
        {
            cancel_return();
        }

        /// @brief 再有効化で空き Page を再使用する場合も古い返却予約を残さない
        void cancel_return() noexcept
        {
            if (m_owner)
            {
                m_owner->unlink(*this);
            }
        }

      private:
        /// @brief 残り枠から実際の返却数だけを引き、空き Page が残っている場合に true を返す
        [[nodiscard]] virtual bool return_pages(std::size_t &a_remaining) noexcept = 0;

        ManagedPageQueue *m_owner = nullptr;
        Source *m_previous = nullptr;
        Source *m_next = nullptr;
    };

    /// @brief Owner が最初の更新を通知するまでは、単体利用と同様に同期で全て返す
    ManagedPageQueue() = default;
    ManagedPageQueue(const ManagedPageQueue &) = delete;
    ManagedPageQueue &operator=(const ManagedPageQueue &) = delete;

    /// @brief 先にキューが終了する場合も借用を外す。残った Page は各 Heap が所有する
    ~ManagedPageQueue()
    {
        while (m_head)
        {
            unlink(*m_head);
        }
    }

    /// @brief 更新の先頭で以前から待っている Heap を優先する。無効な Script だけの更新でも呼ぶ
    /// 時間枠が正なら最初の返却開始から計測する。OS の処理中断を含むため、上限は努力目標となる
    void begin_update(std::size_t a_pageLimit, std::chrono::microseconds a_timeLimit = {}) noexcept
    {
        m_remaining = a_pageLimit;
        m_timeLimit = a_timeLimit;
        m_hasStarted = false;
        while (m_head && m_remaining)
        {
            if (drain(*m_head))
            {
                break;
            }
            unlink(*m_head);
        }
    }

    /// @brief 呼出中に残り枠まで返し、残った分だけを次回以降に回す
    void schedule(Source &a_source) noexcept
    {
        if (a_source.m_owner || !drain(a_source))
        {
            return;
        }
        a_source.m_owner = this;
        a_source.m_previous = m_tail;
        if (m_tail)
        {
            m_tail->m_next = &a_source;
        }
        else
        {
            m_head = &a_source;
        }
        m_tail = &a_source;
    }

  private:
    /// @brief 同じ Heap だけで枠を使い切る場合も、最大 32 枚ごとに経過時間を確認する
    [[nodiscard]] bool drain(Source &a_source) noexcept
    {
        if (m_timeLimit.count() <= 0 || !m_remaining)
        {
            return a_source.return_pages(m_remaining);
        }
        constexpr std::size_t k_chunk = 32;
        do
        {
            const auto now = std::chrono::steady_clock::now();
            if (!m_hasStarted)
            {
                m_start = now;
                m_hasStarted = true;
            }
            else if (now - m_start >= m_timeLimit)
            {
                m_remaining = 0;
                return a_source.return_pages(m_remaining);
            }
            const auto offered = (std::min)(m_remaining, k_chunk);
            auto left = offered;
            const bool pending = a_source.return_pages(left);
            m_remaining -= offered - left;
            if (!pending)
            {
                return false;
            }
        } while (m_remaining);
        return true;
    }

    /// @brief 再有効化や Scene 終了時に、先頭以外の予約も他の Heap を辿らず外す
    void unlink(Source &a_source) noexcept
    {
        if (a_source.m_previous)
        {
            a_source.m_previous->m_next = a_source.m_next;
        }
        else
        {
            m_head = a_source.m_next;
        }
        if (a_source.m_next)
        {
            a_source.m_next->m_previous = a_source.m_previous;
        }
        else
        {
            m_tail = a_source.m_previous;
        }
        a_source.m_owner = nullptr;
        a_source.m_previous = nullptr;
        a_source.m_next = nullptr;
    }

    Source *m_head = nullptr;
    Source *m_tail = nullptr;
    std::size_t m_remaining = (std::numeric_limits<std::size_t>::max)();
    std::chrono::microseconds m_timeLimit{};
    std::chrono::steady_clock::time_point m_start{};
    bool m_hasStarted = false;
};
} // namespace cue

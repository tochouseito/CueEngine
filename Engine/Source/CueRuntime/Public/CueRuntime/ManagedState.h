#pragma once

#include <span>

#include <CueRuntime/ManagedCallbackHeap.h>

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
class ManagedStateHeap final : public ManagedCallbackHeap<ManagedState>
{
  public:
    using ManagedCallbackHeap<ManagedState>::ManagedCallbackHeap;
    using Scope = Callback<std::span<const ManagedRef>>;

    /// @brief 既定値を含む State を作成し、このインスタンス専用の参照を返す
    [[nodiscard]] ManagedRef create(double a_value = 0.0)
    {
        return allocate(a_value);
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
};
} // namespace cue

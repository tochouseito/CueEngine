#pragma once

#include <cstdint>
#include <memory_resource>
#include <type_traits>
#include <utility>
#include <variant>

#include <CueRuntime/ManagedCallbackHeap.h>

namespace cue
{
/// @brief Script 専用の型付き非所有参照。値のコピーでは参照先を複製しない
template <typename T> struct ManagedHandle final
{
    ManagedRef reference;

    /// @brief 空の参照同士、または同じ Heap と世代を持つ参照同士が一致する
    [[nodiscard]] bool operator==(const ManagedHandle &a_other) const noexcept
    {
        return reference.owner == a_other.reference.owner && reference.index == a_other.reference.index &&
               reference.generation == a_other.reference.generation;
    }

    /// @brief 参照先はマーク時に一度だけ探索する
    void trace(const auto &a_mark) const noexcept
    {
        a_mark(reference);
    }
};

/// @brief 値型のメンバーも再帰的に列挙する。数値や文字列などの葉は走査しない
template <typename T> void trace_managed(const auto &a_mark, const T &a_value) noexcept
{
    if constexpr (requires { a_value.trace(a_mark); })
    {
        static_assert(noexcept(a_value.trace(a_mark)));
        a_value.trace(a_mark);
    }
}

namespace detail
{
/// @brief 異なる型の循環も一つの Heap 内で追跡する。型数と格納領域は Script ごとに決まる
template <typename... Types> struct ManagedObject final
{
    std::variant<Types...> value;

    /// @brief 参照先を最終位置に直接構築し、未完成の値を公開しない
    template <typename T, typename... Args>
    explicit ManagedObject(std::in_place_type_t<T> a_tag, Args &&...a_args)
        : value(a_tag, std::forward<Args>(a_args)...)
    {
    }

    /// @brief 構築時以外に型を変更しないため、保持する値は必ず有効
    void trace(const auto &a_mark) const noexcept
    {
        std::visit([&](const auto &a_value) noexcept { trace_managed(a_mark, a_value); }, value);
    }

    /// @brief 同じ世代でも型が一致しなければ解決しない
    template <typename T> [[nodiscard]] T *get() noexcept
    {
        return std::get_if<T>(&value);
    }
};

/// @brief 単一型では判別子とそのアラインメントを省き、従来の State と同じページ密度を保つ
template <typename T> struct ManagedObject<T> final
{
    T value;

    /// @brief 単一の型を直接構築する
    template <typename... Args>
    explicit ManagedObject(std::in_place_type_t<T>, Args &&...a_args) : value(std::forward<Args>(a_args)...)
    {
    }

    /// @brief 型判定なしで格納値から到達可能な参照を辿る
    void trace(const auto &a_mark) const noexcept
    {
        trace_managed(a_mark, value);
    }

    /// @brief コンパイル時に一意の型だけを許可する
    template <typename U> [[nodiscard]] U *get() noexcept
    {
        static_assert(std::is_same_v<U, T>);
        return &value;
    }
};
} // namespace detail

/// @brief 生成した Behaviour が所有する。Owner Thread でのみ利用し、他の Script に参照を持ち出さない
template <typename... Types> class ManagedObjectHeap final : public ManagedCallbackHeap<detail::ManagedObject<Types...>>
{
    using base = ManagedCallbackHeap<detail::ManagedObject<Types...>>;

  public:
    using base::base;

    /// @brief Scope 終了時に最新のフィールドを読む。再入中は外側のローカル変数を保護する
    template <typename Roots>
    [[nodiscard]] auto scope(Roots a_roots, bool a_isDisabling = false, ManagedPageQueue *a_queue = nullptr) noexcept
    {
        static_assert(std::is_nothrow_move_constructible_v<Roots>);
        return typename base::template Callback<Roots>(*this, std::move(a_roots), a_isDisabling, a_queue);
    }

    /// @brief コレクションの可変長領域も Heap の予算に含める
    template <typename T, typename... Args> [[nodiscard]] ManagedHandle<T> create(Args &&...a_args)
    {
        // 先頭が bool の集成体など、ポインターを暗黙変換できるユーザー型を除外する
        if constexpr (requires { T::k_usesHeapResource; })
        {
            return {this->allocate(std::in_place_type<T>, this->m_allocator->resource(),
                                   std::forward<Args>(a_args)...)};
        }
        else
        {
            return {this->allocate(std::in_place_type<T>, std::forward<Args>(a_args)...)};
        }
    }

    /// @brief コールバック終了まで借用する。世代をまたぐ参照や null は Script の例外境界へ伝える
    template <typename T> [[nodiscard]] T &get(ManagedHandle<T> a_reference)
    {
        auto *entry = this->m_heap.resolve(a_reference.reference);
        auto *value = entry ? entry->template get<T>() : nullptr;
        if (!value)
        {
            throw Error{ErrorCategory::InvalidState, "Cue.Object.null"};
        }
        return *value;
    }

    /// @brief 参照の変更を通知してから借用する。読み取りだけの更新で全走査しない
    template <typename T> [[nodiscard]] T &edit(ManagedHandle<T> a_reference)
    {
        this->references_changed();
        return get(a_reference);
    }
};
} // namespace cue

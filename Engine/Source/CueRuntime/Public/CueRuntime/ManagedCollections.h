#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <unordered_map>
#include <utility>
#include <vector>

#include <CueRuntime/ManagedObjects.h>

namespace cue
{
namespace detail
{
/// @brief C# の Count と Length を表現できる要素数に限定する
[[nodiscard]] inline std::size_t collection_size(std::uint64_t a_size)
{
    if (a_size > (std::numeric_limits<std::int32_t>::max)())
    {
        throw Error{ErrorCategory::InvalidArgument, "Cue.Collection.size"};
    }
    return static_cast<std::size_t>(a_size);
}

/// @brief 列挙中の構造変更を、無効なイテレーターを参照する前に検出する
template <typename Container> class ManagedCursor final
{
  public:
    /// @brief 最外周のコールバックが終わるまでコンテナの所有者は回収されない
    ManagedCursor(const Container &a_values, const std::uint64_t &a_version)
        : m_values(a_values), m_position(a_values.begin()), m_version(a_version), m_expected(a_version)
    {
    }

    /// @brief 最後の要素を列挙した後の変更も検出する
    [[nodiscard]] bool has_next() const
    {
        if (m_version != m_expected)
        {
            throw Error{ErrorCategory::InvalidState, "Cue.Collection.modified"};
        }
        return m_position != m_values.end();
    }

    /// @brief 値型は複写し、参照型は Handle だけを複写する
    [[nodiscard]] auto next()
    {
        if (!has_next())
        {
            throw Error{ErrorCategory::InvalidState, "Cue.Collection.end"};
        }
        if constexpr (requires { typename Container::key_type; })
        {
            return *m_position++;
        }
        else
        {
            return (m_position++)->value;
        }
    }

  private:
    const Container &m_values;
    typename Container::const_iterator m_position;
    const std::uint64_t &m_version;
    const std::uint64_t m_expected;
};
} // namespace detail

/// @brief 配列と List で共通の要素領域。bool も通常の値として保持する
template <typename T, bool Fixed> class ManagedSequence final
{
    struct Cell final
    {
        T value{};
    };

  public:
    static constexpr bool k_usesHeapResource = true;

    /// @brief 配列は初期要素数、List は予約容量として指定する
    explicit ManagedSequence(std::pmr::memory_resource *a_resource, std::uint64_t a_size = 0)
        : m_values(a_resource)
    {
        if constexpr (Fixed)
        {
            m_values.resize(detail::collection_size(a_size));
        }
        else
        {
            m_values.reserve(detail::collection_size(a_size));
        }
    }

    /// @brief 配列は固定長、List は現在の要素数を返す
    [[nodiscard]] std::int32_t count() const noexcept
    {
        return static_cast<std::int32_t>(m_values.size());
    }

    /// @brief 添字の範囲外を Script の例外境界へ伝える
    [[nodiscard]] T &at(std::uint64_t a_index)
    {
        if (a_index >= m_values.size())
        {
            throw Error{ErrorCategory::InvalidArgument, "Cue.Collection.index"};
        }
        return m_values[static_cast<std::size_t>(a_index)].value;
    }

    /// @brief List の値の置き換えは列挙を失効させる。配列の要素更新は許可する
    void set(std::uint64_t a_index, T a_value)
    {
        at(a_index) = std::move(a_value);
        if constexpr (!Fixed)
        {
            ++m_version;
        }
    }

    /// @brief 上限と割当成功を確認してから変更を通知する
    void add(T a_value) requires(!Fixed)
    {
        (void)detail::collection_size(m_values.size() + 1);
        m_values.push_back({std::move(a_value)});
        ++m_version;
    }

    /// @brief 値型は内容、参照型は同一性で先頭から検索する
    [[nodiscard]] std::int32_t index_of(const T &a_value) const
    {
        const auto it = std::ranges::find_if(m_values, [&](const Cell &a_cell) { return a_cell.value == a_value; });
        return it == m_values.end() ? -1 : static_cast<std::int32_t>(it - m_values.begin());
    }

    /// @brief 同値な要素の有無を返す
    [[nodiscard]] bool contains(const T &a_value) const
    {
        return index_of(a_value) >= 0;
    }

    /// @brief 範囲を検査してから後続の要素を詰める
    void remove_at(std::uint64_t a_index) requires(!Fixed)
    {
        (void)at(a_index);
        m_values.erase(m_values.begin() + static_cast<std::ptrdiff_t>(a_index));
        ++m_version;
    }

    /// @brief 先頭の一致だけを削除する。見つからない場合は列挙を維持する
    bool remove(const T &a_value) requires(!Fixed)
    {
        const auto index = index_of(a_value);
        if (index < 0)
        {
            return false;
        }
        remove_at(index);
        return true;
    }

    /// @brief 容量は再使用し、要素が保持していた参照だけを外す
    void clear() requires(!Fixed)
    {
        m_values.clear();
        ++m_version;
    }

    /// @brief 格納順で列挙する。Owner Thread の現在のコールバック内だけで使う
    [[nodiscard]] auto cursor() const
    {
        return detail::ManagedCursor(m_values, m_version);
    }

    /// @brief 実際に格納された要素だけを GC に渡す
    void trace(const auto &a_mark) const noexcept
    {
        for (const auto &element : m_values)
        {
            trace_managed(a_mark, element.value);
        }
    }

  private:
    std::pmr::vector<Cell> m_values;
    std::uint64_t m_version = 0;
};

template <typename T> using ManagedArray = ManagedSequence<T, true>;
template <typename T> using ManagedList = ManagedSequence<T, false>;

/// @brief キーごとに一つの値を保持する。列挙順に依存せず、列挙中の書き換えは禁止する
template <typename K, typename V> class ManagedDictionary final
{
  public:
    static constexpr bool k_usesHeapResource = true;

    /// @brief 要素とハッシュ表を所有元と同じメモリ予算に含める
    explicit ManagedDictionary(std::pmr::memory_resource *a_resource, std::uint64_t a_capacity = 0)
        : m_values(a_resource)
    {
        if (a_capacity)
        {
            m_values.reserve(detail::collection_size(a_capacity));
        }
    }

    /// @brief 現在のキー数を返す
    [[nodiscard]] std::int32_t count() const noexcept
    {
        return static_cast<std::int32_t>(m_values.size());
    }

    /// @brief 未登録キーの参照で既定値のエントリを作らない
    [[nodiscard]] const V &at(const K &a_key) const
    {
        const auto it = m_values.find(a_key);
        if (it == m_values.end())
        {
            throw Error{ErrorCategory::InvalidArgument, "Cue.Dictionary.key"};
        }
        return it->second;
    }

    /// @brief キーの存在だけを調べる
    [[nodiscard]] bool contains_key(const K &a_key) const
    {
        return m_values.contains(a_key);
    }

    /// @brief キーがなければ out に既定値を渡す
    bool try_get_value(const K &a_key, V &a_result) const
    {
        const auto it = m_values.find(a_key);
        a_result = it == m_values.end() ? V{} : it->second;
        return it != m_values.end();
    }

    /// @brief 既存の値を置き換える。存在しなければ追加する
    void set(K a_key, V a_value)
    {
        if (!contains_key(a_key))
        {
            (void)detail::collection_size(m_values.size() + 1);
        }
        m_values.insert_or_assign(std::move(a_key), std::move(a_value));
        ++m_version;
    }

    /// @brief 既存キーなら値を維持し、重複を呼び出し元に知らせる
    bool try_add(K a_key, V a_value)
    {
        if (contains_key(a_key))
        {
            return false;
        }
        (void)detail::collection_size(m_values.size() + 1);
        m_values.emplace(std::move(a_key), std::move(a_value));
        ++m_version;
        return true;
    }

    /// @brief Add ではキーの重複をエラーとして扱う
    void add(K a_key, V a_value)
    {
        if (!try_add(std::move(a_key), std::move(a_value)))
        {
            throw Error{ErrorCategory::InvalidArgument, "Cue.Dictionary.duplicate"};
        }
    }

    /// @brief 既存キーだけを削除する
    bool remove(const K &a_key)
    {
        if (!m_values.erase(a_key))
        {
            return false;
        }
        ++m_version;
        return true;
    }

    /// @brief 全キーを削除し、今の列挙を失効させる
    void clear()
    {
        m_values.clear();
        ++m_version;
    }

    /// @brief 列挙時に表全体を複製しない
    [[nodiscard]] auto cursor() const
    {
        return detail::ManagedCursor(m_values, m_version);
    }

    /// @brief 削除済みの値はマーク対象に含めない
    void trace(const auto &a_mark) const noexcept
    {
        for (const auto &[key, value] : m_values)
        {
            trace_managed(a_mark, key);
            trace_managed(a_mark, value);
        }
    }

  private:
    std::pmr::unordered_map<K, V> m_values;
    std::uint64_t m_version = 0;
};
} // namespace cue

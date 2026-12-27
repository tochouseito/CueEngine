#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include <Memory/PagePool.h>

namespace cue
{
namespace detail
{
/// @brief 連続配置の MicroArray と空き Page を個別に返す GC が同じサイズ・配置・再利用規則を使う
template <typename T> struct MicroPage final
{
    static constexpr std::size_t k_bytes = (std::max)(std::size_t{4096}, sizeof(T));
    static constexpr std::size_t k_capacity = std::bit_floor(k_bytes / sizeof(T));

    /// @brief 実領域の取得は最初の要素の追加まで遅らせる
    [[nodiscard]] static std::unique_ptr<PagePool> create_pool(const MemoryAllocator &a_allocator,
                                                               std::size_t a_retainedPages = 2)
    {
        constexpr auto k_maxPages = (std::numeric_limits<std::size_t>::max)() / k_bytes;
        auto pool = PagePool::create(a_allocator, {k_bytes, alignof(T), k_maxPages, a_retainedPages});
        if (auto *error = pool.try_error())
        {
            throw std::move(*error);
        }
        return pool.take_value();
    }

    /// @brief 要素の構築・破棄は呼出側で行う。Lease の返却後に data を使用しない
    [[nodiscard]] static T *address(std::byte *a_data, std::size_t a_local) noexcept
    {
        return reinterpret_cast<T *>(a_data + a_local * sizeof(T));
    }
};
} // namespace detail

/// @brief 同じ型の値をページ内に連続配置する。Allocator は配列の破棄まで借用する
/// 末尾への追加では既存の値を移動しない。削除した値の参照は失効する。構造変更は Owner Thread 専用
/// 構造変更がない間は異なる要素を並列に操作できる。各要素の同期は呼出側が管理する
template <typename T> class MicroArray final
{
    static_assert(std::is_nothrow_destructible_v<T>);

    // 2 の累乗に揃え、添字から Page と Page 内の位置を定数演算で求める
    static constexpr std::size_t k_elementsPerPage = detail::MicroPage<T>::k_capacity;

    struct Page final
    {
        PageLease lease;
        std::byte *data;
    };

  public:
    /// @brief 型ごとの PagePool を所有し、実領域は最初の追加まで確保しない
    /// Pool の生成失敗は Error を送出し、構築途中の資源は回収する
    explicit MicroArray(const MemoryAllocator &a_allocator) : m_pool(detail::MicroPage<T>::create_pool(a_allocator))
    {
    }

    /// @brief 更新を終えてから要素を破棄し、全 Page を Pool とともに回収する
    ~MicroArray()
    {
        while (m_size != 0)
        {
            pop_back();
        }
    }
    MicroArray(const MicroArray &) = delete;
    MicroArray &operator=(const MicroArray &) = delete;

    /// @brief 一つの Page に収まる要素数を返す
    [[nodiscard]] static constexpr std::size_t page_capacity() noexcept
    {
        return k_elementsPerPage;
    }

    /// @brief 構築済みの要素数を返す
    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_size;
    }

    /// @brief 範囲内の要素を借用する。追加の際もアドレスは変わらない
    [[nodiscard]] T &operator[](std::size_t a_index) noexcept
    {
        return *std::launder(address(a_index));
    }

    /// @brief 範囲内の要素を読み取り専用で借用する
    [[nodiscard]] const T &operator[](std::size_t a_index) const noexcept
    {
        return *std::launder(address(a_index));
    }

    /// @brief 未構築の末尾に値を構築し、成功時にだけサイズを増やす
    /// Page 確保は Error、管理領域確保と要素構築は元の例外を送出する。失敗時に既存要素は移動しない
    template <typename... Args> T &emplace_back(Args &&...a_args)
    {
        const bool needsPage = m_size % k_elementsPerPage == 0;
        if (needsPage)
        {
            auto acquired = m_pool->acquire();
            if (auto *error = acquired.try_error())
            {
                throw std::move(*error);
            }
            auto lease = acquired.take_value();
            auto *data = lease.bytes().data();
            m_pages.push_back({std::move(lease), data});
        }
        try
        {
            auto *value = std::construct_at(address(m_size), std::forward<Args>(a_args)...);
            ++m_size;
            return *value;
        }
        catch (...)
        {
            if (needsPage)
            {
                m_pages.pop_back();
            }
            throw;
        }
    }

    /// @brief 空でない配列の末尾を破棄し、不要になった Page を返却する
    void pop_back() noexcept
    {
        --m_size;
        std::destroy_at(&(*this)[m_size]);
        if (m_size % k_elementsPerPage == 0)
        {
            m_pages.pop_back();
        }
    }

  private:
    /// @brief 確保済み Page のスロットを指す。要素の生存期間はアクセス元で区別する
    [[nodiscard]] T *address(std::size_t a_index) const noexcept
    {
        const auto &page = m_pages[a_index / k_elementsPerPage];
        return detail::MicroPage<T>::address(page.data, a_index % k_elementsPerPage);
    }

    std::unique_ptr<PagePool> m_pool;
    std::vector<Page> m_pages;
    std::size_t m_size = 0;
};
} // namespace cue

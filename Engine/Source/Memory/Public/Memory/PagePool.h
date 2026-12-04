#pragma once

#include <cstddef>
#include <memory>
#include <span>

#include <Foundation/Result.h>
#include <Memory/MemoryAllocator.h>

namespace cue
{
namespace detail
{
struct PagePoolState;
}

/// @brief 貸出しと再利用の単位を Pool ごとに設定する
struct PagePoolDesc final
{
    std::size_t pageSize = 0;
    std::size_t alignment = alignof(std::max_align_t);
    // 貸出中・再利用待ち・確保や解放の途中にある領域を合計した上限
    std::size_t maxPages = 0;
    std::size_t maxRetainedPages = 0;
};

/// @brief 貸出中と再利用待ちのページを計測する
struct PagePoolStatistics final
{
    std::size_t inUsePages = 0;
    std::size_t retainedPages = 0;
    std::size_t peakInUsePages = 0;
    std::size_t inUseBytes = 0;
    std::size_t retainedBytes = 0;
    std::size_t peakInUseBytes = 0;
};

/// @brief 1 ページを一意所有し、破棄時に返却する
/// Thread 間で所有権を移せる。同じ Lease の操作と領域へのアクセスは呼出側で同期する
/// Pool や Allocator の停止・破棄をまたいで保持できる。返却後は領域とその借用を使わない
class PageLease final
{
    friend class PagePool;

  public:
    /// @brief 領域を持たない Lease を構築する
    PageLease() noexcept = default;
    /// @brief ページのアドレスを保ったまま所有権を移す
    PageLease(PageLease &&) noexcept = default;
    /// @brief 保持中のページを返却してから所有権を移す
    PageLease &operator=(PageLease &&a_other) noexcept;
    PageLease(const PageLease &) = delete;
    PageLease &operator=(const PageLease &) = delete;
    /// @brief 保持中のページを返却する
    ~PageLease();

    /// @brief 返却まで書込み用領域を借用する
    [[nodiscard]] std::span<std::byte> bytes() & noexcept;
    /// @brief 返却まで読取り用領域を借用する
    [[nodiscard]] std::span<const std::byte> bytes() const & noexcept;
    std::span<std::byte> bytes() && = delete;
    std::span<const std::byte> bytes() const && = delete;
    /// @brief 領域のサイズを返す。空の場合は 0
    [[nodiscard]] std::size_t size() const noexcept;
    /// @brief 領域が保証するアラインメントを返す。空の場合は 0
    [[nodiscard]] std::size_t alignment() const noexcept;
    /// @brief ページを明示的に返却する。空の Lease に対しても呼び出せる
    void reset() noexcept;

  private:
    /// @brief 確保済みページと返却先の状態を受け取る
    PageLease(MemoryBuffer a_buffer, std::shared_ptr<detail::PagePoolState> a_state) noexcept;

    MemoryBuffer m_buffer;
    std::shared_ptr<detail::PagePoolState> m_state;
};

/// @brief 固定サイズの連続ページを上限内で確保し、返却されたページを再利用する
/// Allocator を借用する。先に Pool を停止して全 acquire の完了を確認し、Pool を破棄してから Allocator を破棄する
/// acquire、statistics、shutdown と個々の Lease の返却は並行実行できる
class PagePool final
{
    struct CreateToken final
    {
    };

  public:
    /// @brief サイズ、アラインメントと上限を検証し、返却に必要な領域を先に確保する
    [[nodiscard]] static Result<std::unique_ptr<PagePool>> create(const MemoryAllocator &a_allocator,
                                                                   PagePoolDesc a_desc);
    /// @brief create 用に空の状態を構築する
    explicit PagePool(CreateToken, const MemoryAllocator &a_allocator, PagePoolDesc a_desc);
    /// @brief 空きページを解放し、貸出中のページは各 Lease の返却時に解放する
    ~PagePool();
    PagePool(const PagePool &) = delete;
    PagePool &operator=(const PagePool &) = delete;

    /// @brief 空きページまたは新規ページを貸し出す。領域は呼出側が初期化する
    /// 上限到達・確保不能・停止時は失敗を返す。貸出しに成功した分だけを集計する
    [[nodiscard]] Result<PageLease> acquire();
    /// @brief 現在の貸出しと再利用待ち、最大貸出し量を複写する
    [[nodiscard]] PagePoolStatistics statistics() const noexcept;
    /// @brief 貸出しを停止し、空きページを解放する。貸出中ページは返却時に解放する
    /// 停止と並行した新規確保は Lease を公開せず、確保を完了した呼出側が領域を回収する
    void shutdown() noexcept;

  private:
    const MemoryAllocator &m_allocator;
    std::shared_ptr<detail::PagePoolState> m_state;
};
} // namespace cue

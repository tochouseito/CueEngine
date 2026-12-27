#pragma once

#include <cstddef>
#include <limits>
#include <memory>
#include <memory_resource>
#include <span>

#include <Foundation/Result.h>

namespace cue
{
class MemoryBudget;

namespace detail
{
struct MemoryState;
}

/// @brief 連続した CPU バイト領域を一意所有し、破棄時に返却する
/// 別 Thread へ所有権を移せる。同じ Buffer の操作と書込みは呼出側で直列化する
/// I/O 等へ借用させる間は領域の所有を維持し、借用完了まで再確保・返却を行わない
class MemoryBuffer final
{
    friend class MemoryAllocator;

  public:
    /// @brief 領域を持たない空の Buffer を構築する
    MemoryBuffer() noexcept = default;
    /// @brief 領域を移し、移動元を空にする。領域のアドレスは維持する
    MemoryBuffer(MemoryBuffer &&) noexcept = default;
    /// @brief 現在の領域を返却してから所有権を移す
    MemoryBuffer &operator=(MemoryBuffer &&) noexcept = default;
    MemoryBuffer(const MemoryBuffer &) = delete;
    MemoryBuffer &operator=(const MemoryBuffer &) = delete;
    /// @brief 残っている領域を返却する
    ~MemoryBuffer() = default;

    /// @brief 返却または再確保まで書込み用のバイト範囲を借用する
    [[nodiscard]] std::span<std::byte> bytes() & noexcept;
    /// @brief 返却または再確保まで読取り用のバイト範囲を借用する
    [[nodiscard]] std::span<const std::byte> bytes() const & noexcept;
    std::span<std::byte> bytes() && = delete;
    std::span<const std::byte> bytes() const && = delete;
    /// @brief 所有している領域のバイト数を返す
    [[nodiscard]] std::size_t size() const noexcept;
    /// @brief 領域が保証するアラインメントを返す。空の場合は 0
    [[nodiscard]] std::size_t alignment() const noexcept;
    /// @brief 領域を明示的に返却し、空にする。繰り返し呼び出せる
    void reset() noexcept;

  private:
    struct Deleter final
    {
        std::shared_ptr<detail::MemoryState> owner;
        std::size_t size = 0;
        std::size_t alignment = 0;
        /// @brief 同じアラインメントで領域を解放し、成功済みの割当てを集計から外す
        void operator()(std::byte *a_data) const noexcept;
    };

    using storage = std::unique_ptr<std::byte, Deleter>;

    /// @brief 確保と集計が完了した領域を受け取る
    explicit MemoryBuffer(storage a_data) noexcept;

    storage m_data{nullptr, Deleter{}};
};

/// @brief 一つの Allocator に要求できる CPU バッファ量の上限
struct MemoryAllocatorDesc final
{
    // 再確保で一時的に共存する新旧領域も含む
    std::size_t byteLimit = (std::numeric_limits<std::size_t>::max)();
    // 任意の共有予算。未指定の Allocator は既存の個別上限だけを使用する
    std::shared_ptr<MemoryBudget> budget;
};

/// @brief 確保に成功した領域のバイト数と件数をまとめて返す
struct MemoryStatistics final
{
    std::size_t allocatedBytes = 0;
    std::size_t peakAllocatedBytes = 0;
    std::size_t allocationCount = 0;
};

/// @brief CPU バッファの確保と使用量を管理する
/// allocate、reallocate、statistics、shutdown は並行呼出し可能。全呼出しを終えてから破棄する
/// 確保済み Buffer は解放に必要な状態を保持し、Allocator の停止や破棄をまたいで返却できる
class MemoryAllocator final : private std::pmr::memory_resource
{
    struct CreateToken final
    {
    };

  public:
    /// @brief 設定された上限と独立した集計を持つ Allocator を作成する
    [[nodiscard]] static Result<std::unique_ptr<MemoryAllocator>> create(MemoryAllocatorDesc a_desc = {});
    /// @brief create 用に所有状態を構築する
    explicit MemoryAllocator(CreateToken, MemoryAllocatorDesc a_desc);
    /// @brief 新規確保を止め、返却済みの状態を解放する
    ~MemoryAllocator() override;

    MemoryAllocator(const MemoryAllocator &) = delete;
    MemoryAllocator &operator=(const MemoryAllocator &) = delete;

    /// @brief 指定アラインメントを満たす未初期化の領域を確保する。サイズ 0 は空の成功値を返す
    /// アラインメントは非零の 2 の累乗とする。容量不足・確保不能時は失敗を返し、使用量を増やさない
    [[nodiscard]] Result<MemoryBuffer> allocate(std::size_t a_size,
                                               std::size_t a_alignment = alignof(std::max_align_t)) const;
    /// @brief 同一 Allocator の領域を再確保し、残る範囲のバイトとアラインメントを保つ
    /// 空の Buffer は新規確保、サイズ 0 は返却とする。失敗した場合は元の領域を保つ
    [[nodiscard]] Result<void> reallocate(MemoryBuffer &a_buffer, std::size_t a_size) const;
    /// @brief 同じ予算と集計を使う PMR 用 Resource を借用する。使用する Container は Allocator より先に破棄する
    [[nodiscard]] std::pmr::memory_resource *resource() noexcept;
    /// @brief 確保済み領域の使用量を複写する。停止後も返却を反映する
    [[nodiscard]] MemoryStatistics statistics() const noexcept;
    /// @brief 成功した確保の累計バイト数を返す。同一更新内で再び解放された確保も含む
    [[nodiscard]] std::size_t total_allocated_bytes() const noexcept;
    /// @brief 共有予算の所有権を複写する。未指定の場合は空。任意 Thread で照会できる
    [[nodiscard]] std::shared_ptr<MemoryBudget> budget() const noexcept;
    /// @brief 新規確保を停止する。確保済み領域はそれぞれの所有者が返却する
    void shutdown() noexcept;

  private:
    /// @brief PMR の要求を同じ確保経路へ通す。失敗は std::bad_alloc で伝える
    void *do_allocate(std::size_t a_bytes, std::size_t a_alignment) override;
    /// @brief 確保時と同じサイズとアラインメントで返却し、集計から外す
    void do_deallocate(void *a_data, std::size_t a_bytes, std::size_t a_alignment) noexcept override;
    /// @brief 同じ Allocator の Resource を使う Container 同士に限り、領域の所有を移せる
    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource &a_other) const noexcept override;

    std::shared_ptr<detail::MemoryState> m_state;
};
} // namespace cue

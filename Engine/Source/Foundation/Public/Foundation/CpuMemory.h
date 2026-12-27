#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string_view>

#include <Foundation/Result.h>
#include <Memory/MemoryAllocator.h>
#include <Memory/MemoryBudget.h>
#include <Memory/PagePool.h>

namespace cue
{
/// @brief Engine が区別する CPU 領域。GPU の Heap と外部 Library の確保は含めない
enum class CpuMemoryUse : std::uint8_t
{
    World,
    Asset,
    Script,
    Render,
    Editor,
    Frame,
    Job,
    Profiler,
    Count
};

/// @brief 計測用に固定した用途名を返す。不正な用途は空とする
[[nodiscard]] std::string_view cpu_memory_name(CpuMemoryUse a_use) noexcept;

/// @brief 対象用途の全 Allocator と共有する予算を設定する。現在の使用量を下回る上限は拒否する
/// 各 Host プロセス内で有効。任意 Thread で呼び出せる。既定の上限は size_t の最大値
[[nodiscard]] Result<void> set_cpu_memory_limit(CpuMemoryUse a_use, std::size_t a_bytes);

/// @brief 同じ用途の Allocator 間で使用量を合算する。未使用または無効な用途は空の統計を返す
/// 任意 Thread で照会でき、呼出しだけでは Allocator や領域を確保しない
[[nodiscard]] MemoryBudgetStatistics cpu_memory_statistics(CpuMemoryUse a_use) noexcept;

/// @brief 指定用途の予算に接続した独立した Allocator を返す。任意 Thread で呼び出せる
/// 破棄後も残る Buffer は最終返却まで同じ予算を使用する
[[nodiscard]] Result<std::unique_ptr<MemoryAllocator>> create_cpu_allocator(CpuMemoryUse a_use);

/// @brief Host プロセス内で共有する用途別 PMR Resource を借用する。初期化失敗や予算不足は bad_alloc
/// 任意 Thread で利用できる。利用する Container は Host 停止までに破棄し、DLL 境界を越えて渡さない
[[nodiscard]] std::pmr::memory_resource *cpu_memory_resource(CpuMemoryUse a_use);

/// @brief ページの大きさと保持上限。両方を 0 にすると直接 PMR から確保する
struct CpuScratchSettings final
{
    std::size_t pageBytes = 4096;
    std::size_t maxRetainedPages = 2;
};

/// @brief 次に作る一時領域から反映する。変更前の貸出は失効せず、同じ用途の予算に含める
/// 設定は任意 Thread から変更できる。作成失敗時は従来の Pool を継続する
[[nodiscard]] Result<void> configure_cpu_scratch(CpuMemoryUse a_use, CpuScratchSettings a_settings);

/// @brief 用途内の再利用待ちページを返却する。貸出中の領域は返却時に解放し、借用を失効させない
/// 任意 Thread から実行できる。次の一時領域は改めて Pool を生成する
void trim_cpu_memory(CpuMemoryUse a_use) noexcept;

/// @brief 処理を抜けるときに一括返却する CPU 一時領域。再入や並列処理では別のページを借りる
/// 作成した Thread 内で使い、借用する全 Container を先に破棄する。確保不能時は bad_alloc
class CpuScratch final
{
  public:
    /// @brief 使用中のページと、超過時の追加確保を同じ用途の予算に含める
    explicit CpuScratch(CpuMemoryUse a_use);
    /// @brief 自身の破棄まで借用する。複数 Thread の同時操作を許さない
    [[nodiscard]] std::pmr::memory_resource *resource() & noexcept;

  private:
    PageLease m_page;
    std::pmr::memory_resource *m_upstream;
    std::optional<std::pmr::monotonic_buffer_resource> m_resource;
};
} // namespace cue

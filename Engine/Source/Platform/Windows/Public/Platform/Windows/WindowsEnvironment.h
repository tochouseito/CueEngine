#pragma once

#include <cstdint>
#include <optional>

#include <Foundation/Result.h>
#include <Platform/SystemEnvironment.h>

namespace cue
{
/// @brief 詳細な CPU Set を使用できない環境では Process の Affinity のみで並列度を求める
enum class WindowsCpuDiscovery
{
    Automatic,
    AffinityOnly,
};

/// @brief 現在の Windows プロセスの環境を取得する
///
/// 呼出側が結果を所有する。任意 Thread から呼び出せる
/// CPU Set 未対応時は Affinity、さらに判別不能なら論理 CPU 1 個として動作する
/// 権限不足・破損した応答・不明な実行 Architecture は失敗として返す
[[nodiscard]] Result<SystemEnvironment> query_windows_environment(
    WindowsCpuDiscovery a_discovery = WindowsCpuDiscovery::Automatic);

/// @brief 現在の空き物理メモリを Byte 数で取得する。取得できなければ空を返す
[[nodiscard]] std::optional<std::uint64_t> query_windows_available_memory() noexcept;
} // namespace cue

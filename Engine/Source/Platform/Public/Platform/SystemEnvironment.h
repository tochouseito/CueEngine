#pragma once

#include <cstdint>
#include <optional>

namespace cue
{
/// @brief 実行中の OS 系統
enum class OperatingSystem
{
    Windows,
};

/// @brief 実行ファイルの命令セット。エミュレーション時も実行対象の形式を返す
enum class ProcessArchitecture
{
    X86,
    X64,
    Arm32,
    Arm64,
    Arm64Ec,
    Unknown,
};

/// @brief OS が報告するバージョン。OS の表示名や機能の有無とは独立する
struct OperatingSystemVersion final
{
    std::uint32_t major = 0;
    std::uint32_t minor = 0;
    std::uint32_t build = 0;
};

/// @brief 起動時の設定決定に使える実行環境を、値として所有する
struct SystemEnvironment final
{
    OperatingSystem operatingSystem = OperatingSystem::Windows;
    ProcessArchitecture processArchitecture = ProcessArchitecture::Unknown;
    // OS が現在のプロセスの既定 Worker に許可する論理 CPU 数。成功時は 1 以上
    std::uint32_t logicalCpuCount = 0;
    // OS バージョンは診断用。取得できなければ空にする
    std::optional<OperatingSystemVersion> operatingSystemVersion;
    // Firmware が報告した搭載量と OS が使用できる総量。現在の空き容量は含まない
    std::optional<std::uint64_t> installedMemoryBytes;
    std::optional<std::uint64_t> usableMemoryBytes;
    // 詳細な CPU Set を取得できず、Affinity または安全側の既定値で Worker 数を決める場合
    bool usesCpuSetFallback = false;
};
} // namespace cue

#include <Platform/Windows/WindowsEnvironment.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <ranges>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace cue
{
namespace
{
/// @brief CPU Set 非対応と権限・データ・メモリの問題を混同しない
[[nodiscard]] bool is_unsupported(std::int64_t a_code) noexcept
{
    return a_code == ERROR_NOT_SUPPORTED || a_code == ERROR_CALL_NOT_IMPLEMENTED ||
           a_code == ERROR_INVALID_FUNCTION || a_code == ERROR_PROC_NOT_FOUND;
}

/// @brief 複数 Group でマスクが空の場合は Worker を増やさず既存の逐次実行を選ぶ
[[nodiscard]] Result<std::uint32_t> query_affinity_count(HANDLE a_process)
{
    using countResult = Result<std::uint32_t>;
    DWORD_PTR processMask = 0;
    DWORD_PTR systemMask = 0;
    if (!GetProcessAffinityMask(a_process, &processMask, &systemMask))
    {
        const auto error = GetLastError();
        if (!is_unsupported(error))
        {
            return countResult::failure({ErrorCategory::PlatformFailure, "GetProcessAffinityMask", error});
        }
        return countResult::success(1);
    }
    return countResult::success(static_cast<std::uint32_t>((std::max)(1, std::popcount(processMask))));
}

/// @brief 実行ファイルの Architecture をコンパイル対象から決定する
constexpr ProcessArchitecture process_architecture() noexcept
{
#if defined(_M_ARM64EC)
    return ProcessArchitecture::Arm64Ec;
#elif defined(_M_ARM64) || defined(__aarch64__)
    return ProcessArchitecture::Arm64;
#elif defined(_M_X64) || defined(__x86_64__)
    return ProcessArchitecture::X64;
#elif defined(_M_IX86) || defined(__i386__)
    return ProcessArchitecture::X86;
#elif defined(_M_ARM) || defined(__arm__)
    return ProcessArchitecture::Arm32;
#else
    return ProcessArchitecture::Unknown;
#endif
}

/// @brief Manifest による互換値の影響を受けずに OS の診断用バージョンを取得する
std::optional<OperatingSystemVersion> operating_system_version() noexcept
{
    using queryVersion = LONG(WINAPI *)(OSVERSIONINFOW *);
    const HMODULE module = GetModuleHandleW(L"ntdll.dll");
    if (!module)
    {
        return std::nullopt;
    }
    const auto query = reinterpret_cast<queryVersion>(GetProcAddress(module, "RtlGetVersion"));
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    if (!query || query(&version) != 0)
    {
        return std::nullopt;
    }
    return OperatingSystemVersion{version.dwMajorVersion, version.dwMinorVersion, version.dwBuildNumber};
}

/// @brief Process Default の CPU Set が無指定なら空を返す。取得途中の変更は再試行する
Result<std::vector<ULONG>> query_default_cpu_sets(HANDLE a_process)
{
    using cpuSetsResult = Result<std::vector<ULONG>>;
    // CPU Set の API を必須 Import にせず、未提供の OS でも代替経路を選択可能にする
    const auto module = GetModuleHandleW(L"kernel32.dll");
    const auto query = module ? std::bit_cast<decltype(&GetProcessDefaultCpuSets)>(
                                    GetProcAddress(module, "GetProcessDefaultCpuSets"))
                              : nullptr;
    if (!query)
    {
        return cpuSetsResult::failure(
            {ErrorCategory::PlatformFailure, "GetProcessDefaultCpuSets", ERROR_PROC_NOT_FOUND});
    }
    std::vector<ULONG> ids;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        ULONG count = 0;
        if (query(a_process, ids.empty() ? nullptr : ids.data(), static_cast<ULONG>(ids.size()), &count))
        {
            ids.resize(count);
            return cpuSetsResult::success(std::move(ids));
        }
        const auto error = GetLastError();
        if (error != ERROR_INSUFFICIENT_BUFFER || count <= ids.size())
        {
            return cpuSetsResult::failure({ErrorCategory::PlatformFailure, "GetProcessDefaultCpuSets", error});
        }
        ids.resize(count);
    }
    return cpuSetsResult::failure({ErrorCategory::PlatformFailure, "GetProcessDefaultCpuSets.changed"});
}

/// @brief 可変長 CPU Set レコードを受け取り、Process の既定 Worker が使える論理 CPU を数える
Result<std::uint32_t> query_cpu_set_count(HANDLE a_process)
{
    using countResult = Result<std::uint32_t>;
    const auto module = GetModuleHandleW(L"kernel32.dll");
    const auto query = module ? std::bit_cast<decltype(&GetSystemCpuSetInformation)>(
                                    GetProcAddress(module, "GetSystemCpuSetInformation"))
                              : nullptr;
    if (!query)
    {
        return countResult::failure(
            {ErrorCategory::PlatformFailure, "GetSystemCpuSetInformation", ERROR_PROC_NOT_FOUND});
    }
    auto defaults = query_default_cpu_sets(a_process);
    if (!defaults.has_value())
    {
        return countResult::failure(*defaults.try_error());
    }
    std::vector<USHORT> groups(GetActiveProcessorGroupCount());
    auto groupCount = static_cast<USHORT>(groups.size());
    if (groups.empty() || !GetProcessGroupAffinity(a_process, &groupCount, groups.data()))
    {
        return countResult::failure({ErrorCategory::PlatformFailure, "GetProcessGroupAffinity", GetLastError()});
    }
    groups.resize(groupCount);

    DWORD_PTR processMask = 0;
    DWORD_PTR systemMask = 0;
    GROUP_AFFINITY primary{};
    if (!GetProcessAffinityMask(a_process, &processMask, &systemMask))
    {
        return countResult::failure({ErrorCategory::PlatformFailure, "GetProcessAffinityMask", GetLastError()});
    }
    if (!GetThreadGroupAffinity(GetCurrentThread(), &primary))
    {
        return countResult::failure({ErrorCategory::PlatformFailure, "GetThreadGroupAffinity", GetLastError()});
    }

    std::vector<std::byte> buffer;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        ULONG bytes = 0;
        auto *records = buffer.empty() ? nullptr : reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data());
        if (!query(records, static_cast<ULONG>(buffer.size()), &bytes, a_process, 0))
        {
            const auto error = GetLastError();
            if (error != ERROR_INSUFFICIENT_BUFFER || bytes <= buffer.size())
            {
                return countResult::failure({ErrorCategory::PlatformFailure, "GetSystemCpuSetInformation", error});
            }
            buffer.resize(bytes);
            continue;
        }

        std::uint32_t available = 0;
        std::uint32_t selected = 0;
        // CPU Set のレコード長は OS が決める。将来の項目が増えても既知部分だけを読む
        for (std::size_t offset = 0; offset < bytes;)
        {
            SYSTEM_CPU_SET_INFORMATION entry{};
            const std::size_t remaining = bytes - offset;
            if (remaining < offsetof(SYSTEM_CPU_SET_INFORMATION, CpuSet))
            {
                return countResult::failure({ErrorCategory::PlatformFailure, "GetSystemCpuSetInformation.record"});
            }
            std::memcpy(&entry, buffer.data() + offset, (std::min)(remaining, sizeof(entry)));
            if (entry.Size < offsetof(SYSTEM_CPU_SET_INFORMATION, CpuSet) || entry.Size > remaining ||
                (entry.Type == CpuSetInformation && entry.Size < sizeof(entry)))
            {
                return countResult::failure({ErrorCategory::PlatformFailure, "GetSystemCpuSetInformation.record"});
            }
            offset += entry.Size;
            if (entry.Type != CpuSetInformation)
            {
                continue;
            }
            const auto &cpu = entry.CpuSet;
            if (std::ranges::find(groups, cpu.Group) == groups.end() ||
                (cpu.Allocated && !cpu.AllocatedToTargetProcess))
            {
                continue;
            }
            // 非零の Hard Affinity は主 Group に対応する。別 Group の番号には使わない
            if (cpu.Group == primary.Group && processMask &&
                (cpu.LogicalProcessorIndex >= std::numeric_limits<DWORD_PTR>::digits ||
                 !(processMask & (DWORD_PTR{1} << cpu.LogicalProcessorIndex))))
            {
                continue;
            }
            ++available;
            if (std::ranges::find(*defaults.try_value(), cpu.Id) != defaults.try_value()->end())
            {
                ++selected;
            }
        }
        // 有効な Set が残らないときは OS が Hard Affinity 内の別 CPU を使う
        if (available > 0)
        {
            return countResult::success(selected > 0 ? selected : available);
        }
        return countResult::failure({ErrorCategory::PlatformFailure, "WindowsEnvironment.no_logical_cpus"});
    }
    return countResult::failure({ErrorCategory::PlatformFailure, "GetSystemCpuSetInformation.changed"});
}
} // namespace

Result<SystemEnvironment> query_windows_environment(WindowsCpuDiscovery a_discovery)
{
    using environmentResult = Result<SystemEnvironment>;
    try
    {
        SystemEnvironment environment;
        environment.processArchitecture = process_architecture();
        if (environment.processArchitecture == ProcessArchitecture::Unknown)
        {
            return environmentResult::failure({ErrorCategory::PlatformFailure, "WindowsEnvironment.architecture"});
        }
        // 詳細な照会に失敗しても、未対応の場合に限り Process の許可範囲で起動する
        const auto process = GetCurrentProcess();
        environment.usesCpuSetFallback = a_discovery == WindowsCpuDiscovery::AffinityOnly;
        auto cpuCount = environment.usesCpuSetFallback ? query_affinity_count(process) : query_cpu_set_count(process);
        if (!cpuCount.has_value() && !environment.usesCpuSetFallback &&
            is_unsupported(cpuCount.try_error()->nativeCode))
        {
            environment.usesCpuSetFallback = true;
            cpuCount = query_affinity_count(process);
        }
        if (!cpuCount.has_value())
        {
            return environmentResult::failure(*cpuCount.try_error());
        }
        environment.logicalCpuCount = *cpuCount.try_value();
        environment.operatingSystemVersion = operating_system_version();

        // 搭載量の取得には Firmware の情報を使い、OS に見える総量と分けて保持する
        ULONGLONG installedKiB = 0;
        if (GetPhysicallyInstalledSystemMemory(&installedKiB) && installedKiB > 0 &&
            installedKiB <= (std::numeric_limits<std::uint64_t>::max)() / 1024)
        {
            environment.installedMemoryBytes = installedKiB * 1024;
        }
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (GlobalMemoryStatusEx(&memory) && memory.ullTotalPhys > 0)
        {
            environment.usableMemoryBytes = memory.ullTotalPhys;
        }
        return environmentResult::success(std::move(environment));
    }
    catch (const std::bad_alloc &)
    {
        return environmentResult::failure({ErrorCategory::PlatformFailure, "WindowsEnvironment.allocation"});
    }
}

std::optional<std::uint64_t> query_windows_available_memory() noexcept
{
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (!GlobalMemoryStatusEx(&memory))
    {
        return std::nullopt;
    }
    return memory.ullAvailPhys;
}
} // namespace cue

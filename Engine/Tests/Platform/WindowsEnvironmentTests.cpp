#include <Platform/Windows/WindowsEnvironment.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace
{
/// @brief 現在のテストプロセスだけに CPU 制約を設定し、終了時に復元する
class ScopedProcessAffinity final
{
public:
    /// @brief Process が現在使用できる CPU のうち 1 個を選ぶ
    ScopedProcessAffinity() noexcept
    {
        DWORD_PTR systemMask = 0;
        const auto process = GetCurrentProcess();
        if (GetProcessAffinityMask(process, &m_original, &systemMask) && m_original != 0)
        {
            // Windows 11 の Group 間 Affinity はこのテストで変更しない
            const auto singleCpu = m_original & (DWORD_PTR{0} - m_original);
            m_hasChanged = SetProcessAffinityMask(process, singleCpu) != FALSE;
        }
    }

    /// @brief テスト内の早期失敗でも元の CPU 制約を戻す
    ~ScopedProcessAffinity()
    {
        if (m_hasChanged)
        {
            SetProcessAffinityMask(GetCurrentProcess(), m_original);
        }
    }

    /// @brief テストの制約が反映されたか返す
    [[nodiscard]] bool has_changed() const noexcept
    {
        return m_hasChanged;
    }

    ScopedProcessAffinity(const ScopedProcessAffinity &) = delete;
    ScopedProcessAffinity &operator=(const ScopedProcessAffinity &) = delete;

private:
    DWORD_PTR m_original = 0;
    bool m_hasChanged = false;
};
} // namespace

/// @brief 診断項目が任意であることと、CPU の制約が実測値へ反映されることを確認する
int main()
{
    const auto environment = cue::query_windows_environment();
    if (!environment.has_value())
    {
        return 1;
    }
    const auto &info = *environment.try_value();
    if (info.operatingSystem != cue::OperatingSystem::Windows ||
        info.processArchitecture == cue::ProcessArchitecture::Unknown || info.logicalCpuCount == 0 ||
        info.logicalCpuCount > GetActiveProcessorCount(ALL_PROCESSOR_GROUPS))
    {
        return 2;
    }
    if ((info.operatingSystemVersion && info.operatingSystemVersion->build == 0) ||
        (info.usableMemoryBytes && *info.usableMemoryBytes == 0) ||
        (info.installedMemoryBytes && *info.installedMemoryBytes == 0))
    {
        return 3;
    }
    // 詳細な CPU Set を使えない動作でも OS の稼働数を超えず、実行可能な CPU が残る
    const auto fallback = cue::query_windows_environment(cue::WindowsCpuDiscovery::AffinityOnly);
    if (!fallback.has_value() || !fallback.try_value()->usesCpuSetFallback ||
        !fallback.try_value()->logicalCpuCount ||
        fallback.try_value()->logicalCpuCount > GetActiveProcessorCount(ALL_PROCESSOR_GROUPS))
    {
        return 6;
    }
    if (GetActiveProcessorGroupCount() == 1)
    {
        const ScopedProcessAffinity affinity;
        if (!affinity.has_changed())
        {
            return 4;
        }
        const auto constrained = cue::query_windows_environment();
        if (!constrained.has_value() || constrained.try_value()->logicalCpuCount != 1)
        {
            return 5;
        }
        // Affinity のみでの起動でも 1 CPU 制限下では不要な Worker を増やさない
        const auto single = cue::query_windows_environment(cue::WindowsCpuDiscovery::AffinityOnly);
        if (!single.has_value() || !single.try_value()->usesCpuSetFallback || single.try_value()->logicalCpuCount != 1)
        {
            return 7;
        }
    }
    return 0;
}

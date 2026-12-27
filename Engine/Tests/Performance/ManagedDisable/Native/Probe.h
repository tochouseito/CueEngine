#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>

#include <Windows.h>
// PSAPI は Windows の型定義を必要とする
#include <psapi.h>

#include <Memory/MemoryActivity.h>
#include <Script/Behaviour.h>

namespace probe
{
inline unsigned tick = 0, disables = 0, enables = 0;
inline bool immediate = false;
constexpr unsigned k_count = 512;
/// @brief 同じフレームの全スクリプトを無効化する
class Actor : public cue::Behaviour
{
  public:
    /// @brief 実装は計測対象の C# から生成する
    void update() override = 0;
    /// @brief 計測専用。生成された Scope へキューを渡さない場合は、全てを同期で返す
    cue::ManagedPageQueue *managed_page_queue() const noexcept
    {
        return immediate ? nullptr : cue::Behaviour::managed_page_queue();
    }
    /// @brief 生成と無効化を 1 Tick ずらして各区間を分離する
    bool sleep_now()
    {
        if (tick >= 75 && tick <= 240 && tick % 15 == 0)
        {
            game_object_ref().set_active(false);
        }
        return tick >= 74 && tick <= 239 && tick % 15 == 14;
    }
    /// @brief 一時参照を回収できた Callback だけを数える
    void check_disable()
    {
        ++disables;
    }
    /// @brief ルートを継承できた Callback だけを数える
    void check_enable()
    {
        ++enables;
    }
};
/// @brief 更新冒頭でメモリを標本化し、無効化と別の Tick に再有効化する
class Control : public cue::Behaviour
{
    struct Sample
    {
        unsigned tick, disables, enables;
        size_t bytes, working, peak;
        std::uint64_t activity;
    };
    std::array<Sample, 300> rows{};

  public:
    /// @brief 実装は計測対象の C# から生成する
    void update() override = 0;
    /// @brief 計測中はメモリに保持し、最後の再有効化が済んでからまとめて出力する
    void drive()
    {
        ++tick;
        if (tick == 1)
        {
            immediate = GetEnvironmentVariableW(L"CUE_GC_IMMEDIATE", nullptr, 0) != 0;
        }
        if (tick > 286)
        {
            return;
        }
        PROCESS_MEMORY_COUNTERS_EX p{};
        if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&p), sizeof(p)))
        {
            throw std::runtime_error("Memory sample failed");
        }
        const auto active = cue::memory_activity();
        rows[tick - 1] = {tick,
                          disables,
                          enables,
                          p.PrivateUsage,
                          p.WorkingSetSize,
                          p.PeakWorkingSetSize,
                          active.allocated - active.released};
        if (tick >= 85 && tick <= 250 && tick % 15 == 10)
        {
            for (unsigned i = 0; i < k_count; ++i)
            {
                find_object("Worker" + std::to_string(i)).set_active(true);
            }
        }
        if (tick == 286)
        {
            wchar_t output[1024]{};
            const auto length = GetEnvironmentVariableW(L"CUE_GC_LOG", output, 1024);
            if (!length || length >= 1024)
            {
                throw std::runtime_error("Invalid CUE_GC_LOG");
            }
            FILE *f = nullptr;
            if (_wfopen_s(&f, output, L"wb") != 0)
            {
                throw std::runtime_error("Cannot open log");
            }
            std::fprintf(f, "tick,disables,enables,private,working,peak,allocated\n");
            for (unsigned i = 0; i < tick; ++i)
            {
                const auto &r = rows[i];
                std::fprintf(f, "%u,%u,%u,%zu,%zu,%zu,%llu\n", r.tick, r.disables, r.enables, r.bytes, r.working,
                             r.peak, r.activity);
            }
            if (std::fclose(f) != 0)
            {
                throw std::runtime_error("Cannot flush log");
            }
        }
    }
};
} // namespace probe

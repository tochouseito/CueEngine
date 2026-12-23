#include "EmergencyOutput.h"

#include <algorithm>
#include <cstdio>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace cue::detail
{
/// @brief File / Logger の故障中も Allocation と再帰を使わず Debugger へ報告する
void emergency_output(const LogRecord &a_record) noexcept
{
    char text[1024]{};
    std::snprintf(text, sizeof(text), "[CueEngine emergency level=%u] %.*s: %.*s (nativeCode=%lld)\n",
                  static_cast<unsigned>(a_record.level),
                  static_cast<int>(std::min(a_record.source.size(), std::size_t(128))),
                  a_record.source.empty() ? "" : a_record.source.data(),
                  static_cast<int>(std::min(a_record.message.size(), std::size_t(700))),
                  a_record.message.empty() ? "" : a_record.message.data(),
                  static_cast<long long>(a_record.nativeCode.value_or(0)));
    wchar_t wide[1024]{};
    // UTF-8 を UTF-16 へ変換し、不正な入力を拒否する
    if (MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, 1024) != 0)
    {
        OutputDebugStringW(wide);
    }
}
} // namespace cue::detail

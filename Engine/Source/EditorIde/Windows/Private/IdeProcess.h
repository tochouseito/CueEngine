#pragma once

#include <span>
#include <string>

#include <Foundation/Path.h>
#include <Foundation/Windows/UniqueKernelHandle.h>

namespace cue::ide_detail
{
using IdeHandle = cue::windows::UniqueKernelHandle;

/// @brief 所有 Bridge の Job / Process / 出力を保持する。IDE 自身は Job から離脱して起動する
struct IdeProcess final
{
    IdeHandle job;
    IdeHandle process;
    IdeHandle output;
};
/// @brief Shell を介さず制限した標準 Handle と一意 Job で Bridge を起動する
[[nodiscard]] Result<IdeProcess> start_bridge(const Path &a_executable, std::span<const std::string> a_arguments);
/// @brief Native 診断を Authoring Error に揃える
[[nodiscard]] Error process_error(const char *a_operation, DWORD a_code = GetLastError());
} // namespace cue::ide_detail

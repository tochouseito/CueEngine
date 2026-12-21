#pragma once

#include <atomic>
#include <memory>
#include <string>

#include <Foundation/Result.h>
#include <Platform/AsyncFile.h>
#include <Platform/Windows/WindowsFileSystem.h>

namespace cue::detail
{
/// @brief FileSystem で検証済みの Native Path から、範囲読込専用の File を開く
[[nodiscard]] Result<std::unique_ptr<IAsyncFile>> open_windows_async_file(
    const std::wstring &a_path, WindowsRangeReadMode a_mode, const std::shared_ptr<std::atomic<bool>> &a_usedFallback);
} // namespace cue::detail

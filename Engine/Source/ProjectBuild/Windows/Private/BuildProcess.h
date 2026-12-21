#pragma once

#include <span>
#include <string>
#include <vector>

#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <Foundation/Windows/UniqueKernelHandle.h>

namespace cue::detail
{
using BuildHandle = cue::windows::UniqueKernelHandle;


/// @brief Build Root Process と子孫の Job、出力 Pipe を所有する
struct BuildProcess final
{
    BuildHandle job;
    BuildHandle process;
    BuildHandle output;
};

/// @brief Command Processor を介さず、CMake と明示引数を継承 Handle 制限付きで起動する
[[nodiscard]] Result<BuildProcess> start_build_process(const Path &a_executable,
                                                       std::span<const std::string> a_arguments,
                                                       const Path &a_directory, const Path &a_vcpkgRoot);
/// @brief 製品を親の Build Job と独立して起動する。Handle を閉じても終了させない
[[nodiscard]] Result<BuildHandle> start_game_process(const Path &a_executable, const Path &a_directory);
/// @brief Package と共有 Tree の排他を共有なし File で非待機取得する。親 Directory は呼出前に用意する
[[nodiscard]] Result<BuildHandle> acquire_build_lock(const Path &a_projectRoot);
/// @brief 所有する排他 File の Handle を閉じ、別 Service の Build を許可する
void release_build_lock(BuildHandle &a_lock) noexcept;
/// @brief Path 識別用の固定長 Hash を生成する。File 内容や資格情報は含めない
[[nodiscard]] std::string build_path_identity(const Path &a_path);
/// @brief Native Error を呼出側へ返す分類へ揃える
[[nodiscard]] Error build_process_error(const char *a_operation, DWORD a_code = GetLastError());
} // namespace cue::detail

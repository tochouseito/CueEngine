#pragma once

#include <string>

#include <Foundation/Path.h>
#include <Foundation/Result.h>

namespace cue
{
class IFileSystem;

namespace detail
{
/// @brief 検証済みの成果物を読み、Manifest と比較する値を返す。読込失敗は呼出側へ返す
[[nodiscard]] Result<std::string> artifact_digest(IFileSystem &a_files, const Path &a_file);
} // namespace detail
} // namespace cue

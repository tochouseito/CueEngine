#pragma once

#include <string>
#include <string_view>

#include <Foundation/Path.h>
#include <Foundation/Result.h>

namespace cue
{
class IFileSystem;

namespace detail
{
/// @brief 検証済みの成果物を読み、Manifest と比較する値を返す。読込失敗は呼出側へ返す
[[nodiscard]] Result<std::string> artifact_digest(IFileSystem &a_files, const Path &a_file);
/// @brief 登録表の原文や固定長の Hash 列を変換せず、CMake と同じ小文字の SHA-256 にする
[[nodiscard]] Result<std::string> text_digest(std::string_view a_text);
} // namespace detail
} // namespace cue

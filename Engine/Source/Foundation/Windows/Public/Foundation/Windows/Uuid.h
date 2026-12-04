#pragma once

#include <string>

#include <Foundation/Result.h>

namespace cue
{
/// @brief 保存形式と同じ非零の小文字 UUID を所有値で返す
/// COM Apartment の初期化を必要とせず、任意 Thread から呼べる
[[nodiscard]] Result<std::string> create_windows_uuid();
} // namespace cue

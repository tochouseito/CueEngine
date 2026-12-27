#pragma once

#include <string>

#include <Foundation/Result.h>

namespace cue
{
/// @brief 検証済みの収録計画を比較する。完成 Pack のハッシュを渡した場合だけ索引を置き換える
[[nodiscard]] Result<std::string> index_assets(const std::string &a_input, const std::string &a_database,
                                               const std::string &a_pack);
} // namespace cue

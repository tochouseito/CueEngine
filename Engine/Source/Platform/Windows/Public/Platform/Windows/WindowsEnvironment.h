#pragma once

#include <Foundation/Result.h>
#include <Platform/SystemEnvironment.h>

namespace cue
{
/// @brief 現在の Windows プロセスの環境を取得する
///
/// 呼出側が結果を所有する。任意 Thread から呼び出せる
/// CPU の許可範囲や実行 Architecture が不明な場合は失敗し、任意の診断項目は取得できたものだけを返す
[[nodiscard]] Result<SystemEnvironment> query_windows_environment();
} // namespace cue

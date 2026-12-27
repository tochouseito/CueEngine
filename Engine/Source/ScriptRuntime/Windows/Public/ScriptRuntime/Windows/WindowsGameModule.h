#pragma once

#include <Foundation/Path.h>
#include <ScriptRuntime/ScriptModule.h>

namespace cue
{
/// @brief 絶対 Path の DLL をロードし、選択した構成の Game Module を所有値として返す
/// Play 子 Process の Owner Thread で呼ぶ。交換対応時は同じ親に世代別コピーを作り DLL の解放後に消す
[[nodiscard]] Result<std::unique_ptr<RuntimeGameModule>> load_windows_game_module(
    const Path &a_file, std::optional<ScriptConfiguration> a_configuration = std::nullopt, bool a_reloadable = false);
} // namespace cue

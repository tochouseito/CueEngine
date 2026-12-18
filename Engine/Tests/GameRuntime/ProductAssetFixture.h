#pragma once

#include <string_view>

#include <Script/Abi.h>

namespace cue::tests::product_assets
{
inline constexpr std::string_view k_nextRoomId = "cd389aa1-7d21-459a-a692-c638ae7f0013";
// 2 つの検証 Script が同じ World Owner 上で切替の合図と要求番号だけを共有する
inline bool g_shouldLeaveRoom = false;
inline CueScriptSceneRequest g_abandoned{};
} // namespace cue::tests::product_assets

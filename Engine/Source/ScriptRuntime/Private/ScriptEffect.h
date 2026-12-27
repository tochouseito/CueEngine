#pragma once

#include <cstdint>

#include <Foundation/Result.h>
#include <Runtime/WorldHandle.h>
#include <Script/Abi.h>

namespace cue
{
class World;
struct ScriptSceneServices;

namespace script_detail
{
/// @brief World の所有 Thread で再生操作を検証し、対象の Effect Instance だけに反映する
[[nodiscard]] Result<void> control_effect(World &a_world, EntityHandle a_target, std::uint32_t a_action, double a_value,
                                          CueScriptString a_name, const ScriptSceneServices &a_scenes);
} // namespace script_detail
} // namespace cue

#pragma once

#include <Runtime/World.h>
#include <Script/Abi.h>

namespace cue
{
/// @brief 描画契約を先に検証し、元の Component は失敗時も変更しない
[[nodiscard]] Result<void> apply_visual(World &a_world, EntityHandle a_target, const CueScriptVisual &a_value);
} // namespace cue

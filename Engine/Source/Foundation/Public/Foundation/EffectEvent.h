#pragma once

#include <cstdint>

namespace cue
{
/// @brief Effect の終了と、差し替え要求だけの終了を区別する。ABI 26 以降は既存値を変更しない
enum class EffectEvent : std::uint32_t
{
    Completed = 1,
    Stopped = 2,
    Replaced = 3,
    SceneDestroyed = 4,
    Cancelled = 5,
    Failed = 6,
    Restarted = 7
};
} // namespace cue

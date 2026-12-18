#pragma once

#include <cstdint>

#include <Runtime/WorldHandle.h>

namespace cue
{
/// @brief 同じ物理 Tick 内で集約した Collider ペアの状態
enum class CollisionPhase : std::uint8_t
{
    Enter,
    Stay,
    Exit
};

/// @brief スクリプトに渡す Collider ペア。Exit の相手はすでに破棄されている場合がある
struct CollisionEvent final
{
    EntityHandle first;
    EntityHandle second;
    CollisionPhase phase = CollisionPhase::Enter;
    bool isTrigger = false;
};
} // namespace cue

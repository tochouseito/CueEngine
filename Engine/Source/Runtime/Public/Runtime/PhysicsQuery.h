#pragma once

#include <Math/Vector3.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
/// @brief World 空間の Ray。方向は物理側で正規化し、距離はメートルで扱う
struct PhysicsRay final
{
    math::float3 origin{};
    math::float3 direction{};
    float distance = 0.0f;
    EntityHandle ignored{};
    bool includesTriggers = false;
};

/// @brief 最も近い物理 Body と接触位置を所有値で返す
struct PhysicsRayHit final
{
    EntityHandle entity{};
    math::float3 position{};
    math::float3 normal{};
    float distance = 0.0f;
};
} // namespace cue

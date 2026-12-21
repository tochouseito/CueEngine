#pragma once

#include <cstdint>

#include <Math/Vector3.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
// Mask の各 bit が Collider の Layer 0〜31 に対応する
inline constexpr std::uint8_t k_physicsLayerCount = 32;

/// @brief World 空間の Ray。方向は物理側で正規化し、距離はメートルで扱う
struct PhysicsRay final
{
    math::float3 origin{};
    math::float3 direction{};
    float distance = 0.0f;
    EntityHandle ignored{};
    bool includesTriggers = false;
    std::uint32_t layers = ~std::uint32_t{0};
};

/// @brief 半径が正の Shape を掃引する。半高 0 は球、正の値は Y 軸方向の Capsule の円柱部分の半高
struct PhysicsShapeCast final
{
    PhysicsRay path;
    float radius = 0.0f;
    float halfHeight = 0.0f;
};

/// @brief World 軸に沿った Box と重なる Collider を検索する
struct PhysicsBoxOverlap final
{
    math::float3 center{};
    math::float3 halfExtents{};
    EntityHandle ignored{};
    bool includesTriggers = false;
    std::uint32_t layers = ~std::uint32_t{0};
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

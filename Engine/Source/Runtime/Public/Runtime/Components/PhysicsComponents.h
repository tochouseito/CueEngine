#pragma once

#include <cstdint>

#include <ECS/ECSManager.h>
#include <Math/Vector3.h>

namespace cue
{
/// @brief Runtime で利用する物理形状。寸法は Entity の Local 空間で指定する
enum class ColliderShape : std::uint8_t
{
    Box,
    Sphere,
    Capsule,
    Mesh,
    Box2D
};

/// @brief Collider の姿勢をどの経路が更新するかを表す
enum class RigidBodyMotion : std::uint8_t
{
    Static,
    Kinematic,
    Dynamic
};

/// @brief 当たり判定の形状。RigidBody の省略時は Static として扱う
struct ColliderComponent final : ecs::IComponentTag
{
    ColliderShape shape = ColliderShape::Box;
    math::float3 halfExtents{0.5f, 0.5f, 0.5f};
    math::float3 offset{};
    float radius = 0.5f;
    // Capsule の円柱部分の半分の長さを表す
    float halfHeight = 0.5f;
    bool isTrigger = false;
    std::uint8_t layer = 0;
};

/// @brief 運動の設定。物理バックエンドの Handle は物理 System が所有する
struct RigidBodyComponent final : ecs::IComponentTag
{
    RigidBodyMotion motion = RigidBodyMotion::Dynamic;
    float mass = 1.0f;
    bool useGravity = true;
};
} // namespace cue

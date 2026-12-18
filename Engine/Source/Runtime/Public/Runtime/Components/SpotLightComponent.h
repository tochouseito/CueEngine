#pragma once

#include <ECS/ECSManager.h>
#include <Math/Vector3.h>

namespace cue
{
/// @brief 色・強度・範囲と照射円錐の半角を持つ。位置と Local -Z は同じ Entity の Transform から取得する
/// World の Owner Thread で利用し、Component の借用は構造変更までに限定する
struct SpotLightComponent final : ecs::IComponentTag
{
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    float range = 4.0f;
    float innerAngleDegrees = 15.0f;
    float outerAngleDegrees = 30.0f;
    bool castsShadow = false;
};
} // namespace cue

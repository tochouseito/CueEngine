#pragma once

#include <ECS/ECSManager.h>
#include <Math/Vector3.h>

namespace cue
{
/// @brief 点光源の色と強度、ワールド距離での照射範囲を持つ。位置は同じ Entity の Transform から取得する
/// World の Owner Thread で利用し、Component の借用は構造変更までに限定する
struct PointLightComponent final : ecs::IComponentTag
{
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    float range = 4.0f;
    bool castsShadow = false;
};
} // namespace cue

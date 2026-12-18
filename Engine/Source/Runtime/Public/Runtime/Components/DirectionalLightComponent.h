#pragma once

#include <ECS/ECSManager.h>
#include <Math/Vector3.h>

namespace cue
{
/// @brief 平行光の色と強度を持つ。光線の向きは同じ Entity の Transform の -Z 軸から得る
/// World の Owner Thread で利用し、Component の借用は構造変更までに限定する
struct DirectionalLightComponent final : ecs::IComponentTag
{
    math::float3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    bool castsShadow = false;
};
} // namespace cue

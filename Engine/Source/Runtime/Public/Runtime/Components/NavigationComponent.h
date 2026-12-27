#pragma once

#include <ECS/ECSManager.h>
#include <Navigation/NavigationSettings.h>

namespace cue
{
/// @brief Scene の移動設定を実行時に複製し、Agent の現在の目的地と到着状態を保持する
struct NavigationComponent final : ecs::IComponentTag
{
    NavigationSettings settings;
    math::float3 destination{};
    NavigationStatus status = NavigationStatus::Idle;
};
} // namespace cue

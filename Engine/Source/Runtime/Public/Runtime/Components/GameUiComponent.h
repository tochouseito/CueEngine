#pragma once

#include <ECS/ECSManager.h>
#include <RenderData/GameUi.h>

namespace cue
{
/// @brief Scene から作った配置と、1 個体ごとに独立する実行中の操作値
struct GameUiComponent final : ecs::IComponentTag
{
    GameUiElement element;
    float value = 0.0f;
    bool isHovered = false;
};
} // namespace cue

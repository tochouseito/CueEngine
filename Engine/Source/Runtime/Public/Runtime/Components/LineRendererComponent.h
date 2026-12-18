#pragma once

#include <ECS/ECSManager.h>
#include <RenderData/RenderLine.h>

namespace cue
{
/// @brief Entity の Transform を使う線分を保つ。GPU の Resource を所有しない
struct LineRendererComponent final : ecs::IComponentTag
{
    RenderLine local;
};
} // namespace cue

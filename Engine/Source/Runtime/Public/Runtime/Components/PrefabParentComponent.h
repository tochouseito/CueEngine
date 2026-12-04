#pragma once

#include <ECS/ECSManager.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
/// @brief Prefab の同一 Instance に属する親の非所有 Handle。利用時は World で世代を確認する
/// Transform は独立した Local 値として扱う。子の行列はこの参照から暗黙に更新しない
struct PrefabParentComponent final : ecs::IComponentTag
{
    EntityHandle parent;
};
} // namespace cue

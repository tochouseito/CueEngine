#pragma once

#include <functional>
#include <memory>
#include <span>

#include <Foundation/Result.h>
#include <Runtime/CollisionEvent.h>
#include <Runtime/WorldSystem.h>

namespace cue
{
/// @brief 1 World の物理状態を所有する PostUpdate System を作る
/// 通知は物理結果を Transform に戻した後、World の Owner Thread で呼ぶ。Span は呼び出し中だけ有効
[[nodiscard]] Result<std::unique_ptr<WorldSystem>> create_physics_system(
    std::function<Result<void>(World &, std::span<const CollisionEvent>)> a_dispatch = {});
} // namespace cue

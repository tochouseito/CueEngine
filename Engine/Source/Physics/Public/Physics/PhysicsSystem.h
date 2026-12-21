#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <Foundation/Result.h>
#include <Runtime/CollisionEvent.h>
#include <Runtime/PhysicsQuery.h>
#include <Runtime/PhysicsSettings.h>
#include <Runtime/WorldSystem.h>

namespace cue
{
class ResourceManager;

/// @brief World が一意所有する物理シミュレーション。公開操作は同じ World の Owner Thread 専用
class PhysicsSimulation : public WorldSystem
{
  public:
    /// @brief 最後に同期した Body から最も近いヒットを返す。初回は初期姿勢から Body を用意する
    [[nodiscard]] virtual Result<std::optional<PhysicsRayHit>> raycast(World &a_world, const PhysicsRay &a_ray) = 0;

    /// @brief Owner Thread で確定済み Body に対し、Shape が最初に当たる位置を返す
    [[nodiscard]] virtual Result<std::optional<PhysicsRayHit>> cast_shape(World &a_world,
                                                                          const PhysicsShapeCast &a_cast) = 0;

    /// @brief Owner Thread で Box と重なる Body の Entity を重複なしで返す
    [[nodiscard]] virtual Result<std::vector<EntityHandle>> overlap_box(World &a_world,
                                                                       const PhysicsBoxOverlap &a_overlap) = 0;
    /// @brief Dynamic Body の重心へ World 空間の力を次の物理 Tick で加える
    [[nodiscard]] virtual Result<void> add_force(World &a_world, EntityHandle a_entity, math::float3 a_force) = 0;
    /// @brief Dynamic Body の重心へ World 空間の力積を次の物理 Tick で加える
    [[nodiscard]] virtual Result<void> add_impulse(World &a_world, EntityHandle a_entity, math::float3 a_impulse) = 0;
};

/// @brief 1 World の物理状態を所有する PostUpdate System を作る
/// 通知は物理結果を Transform に戻した後、World の Owner Thread で呼ぶ。Span は呼び出し中だけ有効
/// Asset Manager の借用は System の停止まで有効とする
[[nodiscard]] Result<std::unique_ptr<PhysicsSimulation>> create_physics_system(
    std::function<Result<void>(World &, std::span<const CollisionEvent>)> a_dispatch = {},
    ResourceManager *a_assets = nullptr, PhysicsSettings a_settings = {});
} // namespace cue

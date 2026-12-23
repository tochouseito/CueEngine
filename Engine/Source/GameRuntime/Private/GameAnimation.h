#pragma once

#include <map>
#include <memory>
#include <vector>

#include <Animation/SkeletalAnimation.h>
#include <Runtime/WorldSystem.h>

namespace cue
{
class PhysicsSimulation;
class SceneStreaming;
class ScriptSystem;

/// @brief Script 更新後の Clip 時刻と移動を確定する。World 所有で他の System は停止まで借用する
class GameAnimation final : public WorldSystem
{
  public:
    /// @brief Model は Scene 公開中だけ参照する。Asset のない World でも通常再生は進行する
    GameAnimation(SceneStreaming *a_scenes, PhysicsSimulation &a_physics, ScriptSystem &a_scripts) noexcept;

    /// @brief Jolt の移動前に Root Motion を Transform へ渡す
    [[nodiscard]] WorldSystemDesc describe() const override;

    /// @brief 遷移の対象時刻を確定して、通過した通知を Script に届ける
    [[nodiscard]] Result<void> update(World &a_world, const WorldUpdateContext &a_context) override;

    /// @brief Jolt が受理した位置で両足を検出し、次の描画向けの補正量を確定する
    [[nodiscard]] Result<void> ground_feet(World &a_world, double a_seconds);

  private:
    struct Sampler final
    {
        std::weak_ptr<const SkinnedMeshData> owner;
        std::unique_ptr<SkeletalAnimation> animation;
        std::vector<math::float4x4> pose;
    };

    SceneStreaming *m_scenes;
    PhysicsSimulation *m_physics;
    ScriptSystem *m_scripts;
    std::map<const SkinnedMeshData *, Sampler> m_samplers;
    bool m_warnedMissingDuration = false;
    bool m_hasFeet = false;
};
} // namespace cue

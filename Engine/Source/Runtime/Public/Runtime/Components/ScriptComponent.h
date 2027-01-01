#pragma once

#include <memory>
#include <vector>

#include <ECS/ECSManager.h>
#include <Foundation/Result.h>
#include <Runtime/WorldHandle.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
class World;

/// @brief 一 Entity の Script 設定を所有する。実行 Instance は ScriptSystem が別に管理する
/// Owner Thread でだけ変更する。構造変更と同じ Callback 中には設定を変更しない
class ScriptComponent final : public ecs::IComponentTag
{
  public:
    /// @brief 空の Script 設定を作る。Instance は生成しない
    ScriptComponent() = default;
    /// @brief Scene とプールの両方で同じ初期設定を複写する。失敗時の実体回収は生成側が担う
    [[nodiscard]] static Result<void> attach(World &a_world, EntityHandle a_entity,
                                             const std::vector<ScriptDescriptor> &a_scripts);
    /// @brief 検証済み候補へ置き換える。失敗時は旧設定を保つ
    [[nodiscard]] Result<void> set_scripts(std::vector<ScriptDescriptor> a_scripts);
    /// @brief 次の設定変更・Component の移動 / 削除まで設定を借用する
    [[nodiscard]] const std::vector<ScriptDescriptor> &scripts() const noexcept;

  private:
    friend class ScriptSystem;
    // 実行リストも同じ設定を所有し、Component の移動や再生成を越えて同一性を比較する
    std::shared_ptr<const std::vector<ScriptDescriptor>> m_scripts;
};
} // namespace cue

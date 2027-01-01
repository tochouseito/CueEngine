#pragma once

#include <Runtime/WorldSystem.h>

namespace cue
{
/// @brief Owner Thread の固定 Tick で経路を割り当てた Camera を更新する。Main Camera は選択しない
class CameraRailSystem final : public WorldSystem
{
  public:
    /// @brief Script が画面座標を評価する前に実行する
    [[nodiscard]] WorldSystemDesc describe() const override;
    /// @brief 経過時間を進めずに開始位置を適用する
    [[nodiscard]] Result<void> initialize(World &a_world) override;
    /// @brief 追加 Scene の初回を含め、有効な Camera を進める
    [[nodiscard]] Result<void> update(World &a_world, const WorldUpdateContext &a_context) override;

  private:
    /// @brief 全 Camera を同じ同期時点の経路と注視先から評価する
    [[nodiscard]] Result<void> apply(World &a_world, double a_deltaSeconds, bool a_refresh);
};
} // namespace cue

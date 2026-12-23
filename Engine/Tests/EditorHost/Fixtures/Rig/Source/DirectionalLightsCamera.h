#pragma once

#include <Script/Behaviour.h>

namespace game
{
/// @brief Play と製品 App で同じ Camera と移動指示を使用する
class DirectionalLightsCamera final : public cue::Behaviour
{
  public:
    void start() override;

    /// @brief 更新 Tick に応じて両方の骨格のアニメーションを切り替える
    void update() override;
};
} // namespace game

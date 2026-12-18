#pragma once

#include <cstdint>
#include <string>

#include <ECS/ECSManager.h>

namespace cue
{
/// @brief Effect Asset の永続 ID と再生開始からの経過時間を World の Owner Thread で保持する
/// Scene Instance を破棄すると再生状態も破棄され、描画側へ Component の参照を渡さない
struct EffectComponent final : ecs::IComponentTag
{
    std::string effectAssetId;
    bool playOnStart = true;
    double ageSeconds = 0.0;
    std::uint32_t seed = 0;
};
} // namespace cue

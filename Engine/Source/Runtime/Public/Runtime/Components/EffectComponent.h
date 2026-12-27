#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <ECS/ECSManager.h>
#include <Foundation/EffectEvent.h>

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
    // Pause では描画を維持し、再開まで時刻と発音タイミングの両方を固定する
    bool isPaused = false;
    float speed = 1.0f;
    bool hasPendingStart = true;
    // Script から借りた文字列を保持せず、同じ Asset の別 Instance と共有しない
    std::vector<std::pair<std::string, float>> parameters;
    // シークと再生のやり直しで、時刻が偶然つながっても以前の粒子を復元しない
    std::uint64_t playbackRevision = 0;
    // 同じ Tick 内に複数回操作されても、Script の呼出中に再入せず順序を維持する
    std::vector<EffectEvent> pendingEvents;
    // 現在の定義について一度だけ計算する。Loop の終端は無限大
    double endSeconds = -1.0;
};
} // namespace cue

#pragma once

#include "DungeonParticipant.h"

namespace game
{
/// @brief 鍵とダメージをプレイヤーの所持品と HP に反映する
class DungeonFeature : public DungeonParticipant
{
  protected:
    /// @brief 鍵を消費して開けた場合だけ成功する
    [[nodiscard]] bool unlock_gate(const cue::ScriptObjectRef &a_player)
    {
        return with_run(a_player, [](DungeonRun &a_run) { return a_run.unlock_gate(); });
    }

    /// @brief 任意の音源が設定されていれば鳴らす
    void play_open_sound(const cue::AudioRef &a_sound)
    {
        if (!a_sound.id.empty())
        {
            play_sound(a_sound);
        }
    }

    /// @brief 接触時点の戦闘状態を再取得し、罠のダメージを適用したか返す
    [[nodiscard]] bool apply_trap(const cue::ScriptObjectRef &a_player, double a_damage)
    {
        return with_run(a_player, [a_damage](DungeonRun &a_run)
        {
            if (!a_run.combat_state().canFight)
            {
                return false;
            }
            a_run.touch_trap(static_cast<int>(std::clamp(a_damage, 1.0, 100.0)));
            return true;
        });
    }
};
} // namespace game

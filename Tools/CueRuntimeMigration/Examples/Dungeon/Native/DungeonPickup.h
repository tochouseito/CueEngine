#pragma once

#include "DungeonParticipant.h"

namespace game
{
/// @brief プレイヤーの所持品に反映されたときだけ成功を返す
class DungeonPickup : public DungeonParticipant
{
  protected:
    /// @brief 回復薬の所持上限を検査して受け取る
    [[nodiscard]] bool collect_potion(const cue::ScriptObjectRef &a_player)
    {
        return with_run(a_player, [](DungeonRun &a_run) { return a_run.collect_potion(); });
    }

    /// @brief 鍵の重複を検査して受け取る
    [[nodiscard]] bool collect_key(const cue::ScriptObjectRef &a_player)
    {
        return with_run(a_player, [](DungeonRun &a_run) { return a_run.collect_key(); });
    }

    /// @brief 番人と扉の状態を検査して部品を受け取る
    [[nodiscard]] bool collect_salvage(const cue::ScriptObjectRef &a_player)
    {
        return with_run(a_player, [](DungeonRun &a_run) { return a_run.collect_salvage(); });
    }
};
} // namespace game

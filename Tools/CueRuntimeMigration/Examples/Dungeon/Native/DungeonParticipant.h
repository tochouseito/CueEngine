#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>

#include <Script/Require.h>

#include "DungeonRun.h"

namespace game
{
/// @brief Scene の世代を跨いで Script や Object のポインタを保持せず、必要な値だけを取り出す
class DungeonParticipant : public cue::Behaviour
{
  public:
    /// @brief 毎フレームの処理は各 C# の Script が行う
    void update() override = 0;

  protected:
    /// @brief Player に属する攻略状態を現在のコールバック内だけ参照する
    template <typename Callback> auto with_run(const cue::ScriptObjectRef &a_player, Callback &&a_callback)
    {
        const auto player = cue::script::require(find_object(a_player).try_object());
        return cue::script::require(player.with_script<DungeonRun>(std::forward<Callback>(a_callback)));
    }

    /// @brief 設定された参照を検証する
    void require_object(const cue::ScriptObjectRef &a_target)
    {
        (void)cue::script::require(find_object(a_target).try_object());
    }

    /// @brief 表示と衝突に使う子オブジェクトの有効状態を同期する
    void set_visible(const cue::ScriptObjectRef &a_target, bool a_visible)
    {
        find_object(a_target).set_active(a_visible);
    }

    /// @brief 戦闘パラメータを値で取得し、再挑戦の世代を返す
    [[nodiscard]] std::uint32_t read_combat_state(const cue::ScriptObjectRef &a_player)
    {
        m_state = with_run(a_player, [](const DungeonRun &a_run) { return a_run.combat_state(); });
        return m_state.attempt;
    }

    /// @brief 同じフレームの取得値からポーズと探索状態を確認する
    [[nodiscard]] bool can_fight() const noexcept { return m_state.canFight; }

    RunCombatState m_state{};
};
} // namespace game

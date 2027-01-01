#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include <Foundation/Result.h>
#include <Runtime/WorldHandle.h>
#include <SceneRuntime/TimelinePlayer.h>
#include <Script/Abi.h>

namespace cue
{
class Scene;

/// @brief 定義と境界は同じ Scene が所有し、次の Scene 公開までだけ参照する。空の境界は一括取消
struct TimelineCommand final
{
    const SceneTimeline *timeline;
    std::optional<TimelineChange> change;
    SceneInstanceHandle owner{};
};

/// @brief 公開中の Scene 実体が所有する演出群。World Owner だけが操作する
class GameTimelines final
{
  public:
    /// @brief Scene を呼出中だけ借りる。全定義の解決に成功した場合だけ置き換える
    [[nodiscard]] Result<void> initialize(const Scene &a_scene);
    /// @brief 固定 Tick の開始時に秒基準を更新し、距離基準は前回の出力だけを破棄する
    [[nodiscard]] Result<void> advance(double a_seconds);
    /// @brief 通知中の再操作は次の取出しまで蓄積する。呼出側は次の Scene 公開前に全件を消費する
    void collect(SceneInstanceHandle a_owner, std::vector<TimelineCommand> &a_output);
    /// @brief この Tick で終了・再発火する旧要求を Script の開始前に識別する
    [[nodiscard]] bool supersedes(std::string_view a_timeline, std::string_view a_event) const noexcept;
    /// @brief 呼出元の Scene 内だけで ID を検索し、同じ表示名の演出を誤操作しない
    [[nodiscard]] Result<CueScriptTimelineInfo> control(std::string_view a_id, std::uint32_t a_operation,
                                                        double a_value, bool a_loop);

  private:
    /// @brief 次の操作で消える境界を操作順に保持する
    [[nodiscard]] Result<void> record(const TimelinePlayer &a_player, bool a_cancel);
    std::vector<TimelinePlayer> m_players;
    std::vector<TimelineCommand> m_commands;
};
} // namespace cue

#pragma once

#include <string>

#include "DungeonUi.h"

namespace game
{
/// @brief セーブ形式の移行と、ゲーム中と共通の設定操作を仲介する
class DungeonTitle : public DungeonUiBehaviour
{
  public:
    /// @brief メニューの遷移は C# 側で決定する
    void update() override = 0;

  protected:
    /// @brief 旧セーブだけは踏破数から再開先を復元する
    void read_checkpoint(const cue::ScriptSceneRef &a_second, const cue::ScriptSceneRef &a_third)
    {
        m_checkpoint = read_campaign_checkpoint();
        if (m_checkpoint.status == CheckpointStatus::Ready)
        {
            if (m_checkpoint.isLegacy)
            {
                m_continueScene = m_checkpoint.progress.clearedDungeons == 1 ? a_second : a_third;
            }
            else
            {
                m_continueScene.id = m_checkpoint.progress.nextScene;
            }
        }
    }

    /// @brief 設定画面の操作を保存し、戻るボタンの入力を返す
    [[nodiscard]] bool draw_settings()
    {
        m_settingsAction = draw_options(RunAction::Close);
        return m_settingsAction == RunAction::Close;
    }

    /// @brief キーボードで閉じる操作と競合しなかった場合だけ設定を反映する
    void apply_settings() { (void)apply_preference(m_settingsAction); }

    /// @brief 保存済みで続きの章があれば再開ボタンを出す
    [[nodiscard]] bool can_continue() const noexcept { return !m_continueScene.id.empty(); }
    /// @brief セーブ済みなら踏破済みも含めて新規開始の前に確認する
    [[nodiscard]] bool has_checkpoint() const noexcept { return m_checkpoint.status == CheckpointStatus::Ready; }
    /// @brief ゲーム本編への遷移先を値で返す
    [[nodiscard]] cue::ScriptSceneRef continue_scene() const { return m_continueScene; }
    /// @brief 踏破数と所持金をタイトル用に整形する
    [[nodiscard]] std::string progress_summary() const
    {
        return "踏破数 " + std::to_string(m_checkpoint.progress.clearedDungeons) + "  /  所持金 " +
               std::to_string(m_checkpoint.progress.gold) + " 金貨";
    }

    /// @brief 続行できない理由と完了を区別して表示する
    [[nodiscard]] std::string checkpoint_message() const
    {
        switch (m_checkpoint.status)
        {
        case CheckpointStatus::Ready:
            return "キャンペーン踏破済み";
        case CheckpointStatus::Invalid:
            return "セーブデータを読み込めません";
        case CheckpointStatus::Missing:
            return "セーブデータがありません";
        }
        return {};
    }

  private:
    cue::ScriptSceneRef m_continueScene;
    CampaignCheckpoint m_checkpoint;
    RunAction m_settingsAction = RunAction::None;
};
} // namespace game

#pragma once

#include <string_view>

#include <Script/Behaviour.h>

#include "DungeonStorage.h"

namespace game
{
enum class RunPhase
{
    Briefing,
    Base,
    Exploring,
    Cleared,
    Defeated,
};

enum class RunPanel
{
    None,
    Inventory,
    Shop,
    Settings,
    Talk,
    Pause,
    PauseSettings,
    ConfirmTitle,
    Credits,
};

enum class RunAction
{
    None,
    Inventory,
    Shop,
    Settings,
    Talk,
    Close,
    BuySword,
    BuyPotion,
    EquipSword,
    UsePotion,
    LowerMaster,
    RaiseMaster,
    LowerBgm,
    RaiseBgm,
    LowerSfx,
    RaiseSfx,
    Retry,
    SaveProgress,
    Begin,
    ChooseScout,
    Pause,
    OpenPauseSettings,
    BackToPause,
    ConfirmTitle,
    Resume,
    NextDungeon,
    Credits,
    ReturnToTitle,
    ExhibitionRestart,
};

enum class OpeningGuide
{
    None,
    BuySword,
    EquipSword,
    Explore,
};

/// @brief 表示中の Tick だけ借用するゲーム状態。入力の成否は呼出側のゲームロジックで決める
struct RunUiView final
{
    RunPhase phase = RunPhase::Base;
    RunPanel panel = RunPanel::None;
    bool atBase = false;
    int hp = 0;
    int maxHp = 0;
    int gold = 0;
    int potions = 0;
    int swordPrice = 0;
    int potionPrice = 0;
    int attack = 0;
    int level = 1;
    int experience = 0;
    int chapterReward = 0;
    int guardsDefeated = 0;
    int guardsRemaining = 0;
    bool ownsSword = false;
    bool swordEquipped = false;
    bool hasSalvage = false;
    bool isFinalDungeon = false;
    bool isCheckpointSaved = false;
    bool canSaveCheckpoint = false;
    bool canReturnToTitle = false;
    bool isFirstDungeon = false;
    bool hasKey = false;
    bool awaitsGate = false;
    bool isGuarding = false;
    bool isPowerReady = false;
    bool canRestartExhibition = false;
    HeroClass hero = HeroClass::Vanguard;
    OpeningGuide openingGuide = OpeningGuide::None;
    std::string_view dungeonName;
    std::string_view briefing;
    std::string_view objective;
    std::string_view swordName;
    std::string_view potionName;
    std::string_view salvageName;
    std::string_view notice;
};

/// @brief Dungeon のゲーム UI を Behaviour の更新中に組み立てる
class DungeonUiBehaviour : public cue::Behaviour
{
  protected:
    /// @brief 現在の画面を描き、その Tick に UI から要求された操作を返す
    [[nodiscard]] RunAction draw_run_ui(const RunUiView &a_view) const;
    /// @brief タイトルと Pause から同じ設定を表示する
    [[nodiscard]] RunAction draw_options(RunAction a_back) const;
    /// @brief Scene の起動時に設定を取り込み、現在の Mixer に反映する
    void load_preferences();
    /// @brief 音量の操作を反映し、該当する操作の場合だけ true を返す
    [[nodiscard]] bool apply_preference(RunAction a_action);
    /// @brief 展示起動の UI と入力だけに表示と操作を許可する
    [[nodiscard]] bool is_exhibition() const noexcept { return m_isExhibition; }
    /// @brief 読み込みに成功した場合にだけ遷移元の Scene を破棄する
    void switch_scene(const cue::ScriptSceneRef &a_target);
    /// @brief 遷移先を待っている間は読み込みを表示し、元の Scene に入力を渡さない
    [[nodiscard]] bool draw_scene_transition() const;
    /// @brief 直近の遷移失敗を画面で通知できるようにする
    [[nodiscard]] bool did_scene_transition_fail() const noexcept;
    /// @brief 遷移元の操作や Trigger を再実行できる状態か判定する
    [[nodiscard]] bool is_scene_transitioning() const noexcept;

  private:
    /// @brief 選択した Bus の音量を反映し、Mixer の値とは別に設定ファイルへ保存する
    void change_volume(cue::ScriptAudioBus a_bus, int &a_volume, int a_delta);

    AudioPreferences m_audio;
    bool m_isExhibition = false;
    bool m_preferenceSaveFailed = false;
    cue::ScriptSceneRequest m_sceneTransition;
};
} // namespace game

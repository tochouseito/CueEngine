#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include <Script/Module.h>

#include "DungeonUi.h"

namespace game
{
/// @brief 敵が Update 内で読む現在のプレイ進行と攻撃情報
struct RunCombatState final
{
    std::uint32_t attempt;
    std::uint32_t attackSequence;
    int strikeDamage;
    float strikeRange;
    int enemyHp;
    int enemyAttack;
    float enemyAttackInterval;
    bool canFight;
    bool isGateOpen;
};

/// @brief Player が所持品と攻略状態を所有し、敵と拾得物は Callback 内で参照する
class DungeonRun : public DungeonUiBehaviour
{
  public:
    /// @brief Game Script の更新は生成された具象型だけが行う
    void update() override = 0;

    /// @brief 敵と拾得物が Callback の間に使用する状態を値で返す
    [[nodiscard]] RunCombatState combat_state() const noexcept;
    /// @brief 探索中の近接攻撃で HP を減らし、0 になった時に敗北へ遷移する
    void take_damage(int a_damage);
    /// @brief 戦闘に勝ったことを記録し、回収部品を拾えるようにする
    void guard_defeated(int a_experience);
    /// @brief 拾得物を受け取り、受け取った場合だけ呼び出し元に true を返す
    [[nodiscard]] bool collect_potion();
    [[nodiscard]] bool collect_salvage();
    [[nodiscard]] bool collect_key();
    /// @brief 鍵を使い、アクティブな扉に開放を許可する
    [[nodiscard]] bool unlock_gate();
    /// @brief 敵からの攻撃とは別に罠のダメージを処理する
    void touch_trap(int a_damage);
    /// @brief 強い攻撃の予備動作をゲーム UI に通知する
    void warn_attack() noexcept;
    /// @brief 複数の敵に命中しても同じ一振りの音は一度だけ再生する
    void strike_hit();

  protected:
    /// @brief 読み込みに失敗した参照は起動時に元のエラーを報告する
    void load_tables(const cue::ScriptObjectRef &a_base, const cue::TableRef<cue::ItemRow> &a_items,
                     const cue::TableRef<cue::EnemyRow> &a_enemies, const cue::TableRef<cue::ItemNameRow> &a_names,
                     const std::string &a_enemyKey);
    /// @brief 再挑戦でも共用する効果音の参照を保持する
    void set_sounds(const cue::AudioRef &a_pickup, const cue::AudioRef &a_swing, const cue::AudioRef &a_hit,
                    const cue::AudioRef &a_hurt, const cue::AudioRef &a_purchase, const cue::AudioRef &a_clear);
    /// @brief ゲーム画面から移動できるシーンを保持する
    void set_scenes(const cue::ScriptSceneRef &a_title, const cue::ScriptSceneRef &a_current,
                    const cue::ScriptSceneRef &a_next, const cue::ScriptSceneRef &a_exhibition);
    /// @brief 章名と案内文、扉の条件を UI と敵の共通状態に反映する
    void set_chapter(const std::string &a_id, const std::string &a_previous, const std::string &a_name,
                     const std::string &a_briefing, bool a_locked);
    /// @brief 章の開始時点で報酬と必要討伐数を確定する
    void set_rewards(double a_reward, double a_count);
    /// @brief 前章と遷移先が一致したチェックポイントだけを引き継ぐ
    void load_progress();
    /// @brief 章の導入へ移る
    void show_briefing() noexcept { m_phase = RunPhase::Briefing; }
    /// @brief 再挑戦時は前の Tick で X を合わせた後に初期位置へ戻す
    void restore_spawn() { transform.set(m_spawn); }
    /// @brief 再挑戦の待ちが発生したか返す
    [[nodiscard]] bool retry_pending() const noexcept { return m_retryPending; }
    /// @brief 画面上のボタンが押された場合にだけ対応する操作を実行する
    [[nodiscard]] bool apply_ui_action();
    /// @brief 拠点で準備中か返す
    [[nodiscard]] bool at_base() const noexcept { return m_phase == RunPhase::Base; }
    /// @brief 探索中か返す
    [[nodiscard]] bool exploring() const noexcept { return m_phase == RunPhase::Exploring; }
    /// @brief 装備を整えて拠点を出たかを判定する
    [[nodiscard]] bool guiding_exit() const noexcept { return opening_guide() == OpeningGuide::Explore; }
    /// @brief 探索の案内が完了したことを記録する
    void complete_guide() noexcept { m_explorationIntroduced = true; }
    /// @brief 報酬対象の部品を所持しているか返す
    [[nodiscard]] bool has_salvage() const noexcept { return m_hasSalvage; }
    /// @brief クリア画面に切り替える
    void mark_cleared() noexcept { m_phase = RunPhase::Cleared; }
    /// @brief 拠点での準備に戻る
    void enter_base() noexcept;
    /// @brief 探索画面に切り替える
    void enter_vault() noexcept;
    /// @brief 攻撃の待ち時間と防御状態を更新する
    void advance_combat(float a_seconds, bool a_guard);
    /// @brief 通常攻撃の待ち時間が終了したか返す
    [[nodiscard]] bool strike_ready() const noexcept { return m_attackCooldown == 0.0f; }
    /// @brief 強攻撃の待ち時間が終了したか返す
    [[nodiscard]] bool power_ready() const noexcept { return m_powerCooldown == 0.0f; }
    /// @brief 移動速度に影響する職業を確認する
    [[nodiscard]] bool is_scout() const noexcept { return m_entryProgress.hero == HeroClass::Scout; }
    /// @brief 入口での防御を解除する
    void lower_guard() noexcept { m_isGuarding = false; }
    /// @brief 展示用の交代先が設定されているか返す
    [[nodiscard]] bool has_restart_scene() const noexcept { return !m_exhibitionStart.id.empty(); }
    /// @brief 展示用の最初の章に戻る
    void restart_exhibition() { apply_action(RunAction::ExhibitionRestart); }
    /// @brief 一回分の状態を初期化し、配置された敵と拾得物へ新しい挑戦を通知する
    void reset_run();
    /// @brief キー入力をパネル操作または戦闘に渡す
    void handle_input();
    /// @brief 通常攻撃または回復待ちのある強攻撃の値を固定して、敵へ通知する
    void swing(bool a_isPowerAttack);
    /// @brief 復帰地点に達した時点の報酬と所持品を保存する
    void save_clear_checkpoint();
    /// @brief 操作可能な状態かを全 Script から同じ基準で判定する
    [[nodiscard]] bool can_play() const noexcept;

  private:
    /// @brief 初章で装備を用意して出発するまで、現在の進行に合う操作を示す
    [[nodiscard]] OpeningGuide opening_guide() const noexcept;
    /// @brief 購入、装備、言語切り替え、再挑戦をゲーム状態に反映する
    void apply_action(RunAction a_action);
    /// @brief HP を減らし、0 になったら結果へ遷移する
    void lose_health(int a_damage);
    /// @brief Scene に音源が割り当てられていれば効果音を一度再生する
    void play_effect(const cue::AudioRef &a_clip) const;
    /// @brief 保存済みの攻略から結果画面を離れられるか確認する
    [[nodiscard]] bool can_return_to_title() const noexcept;
    /// @brief 前章から再開した場合にだけ、途中の章で進行を書き換える
    [[nodiscard]] bool can_save_checkpoint() const noexcept;
    /// @brief Player を入口と同じ X に合わせ、次の Tick で入口を通って拠点へ戻す
    void begin_retry();
    /// @brief 選択言語と保存したデータ表の名前でゲーム UI を構築する
    [[nodiscard]] RunAction display_ui() const;
    /// @brief 次の通知まで、文字列リテラルかこの Run が所有する文字列を参照する
    void notice(std::string_view a_text) noexcept;
    /// @brief 武器を装備していればテーブルの攻撃力を使う
    [[nodiscard]] int attack() const noexcept;
    /// @brief XP の一定量ごとにレベルを増やす
    [[nodiscard]] int level() const noexcept;
    /// @brief クラスとレベルから HP 上限を計算する
    [[nodiscard]] int max_hp() const noexcept;

    cue::AudioRef m_pickupSound;
    cue::AudioRef m_swingSound;
    cue::AudioRef m_hitSound;
    cue::AudioRef m_hurtSound;
    cue::AudioRef m_purchaseSound;
    cue::AudioRef m_clearSound;
    cue::ScriptSceneRef m_title;
    cue::ScriptSceneRef m_currentScene;
    cue::ScriptSceneRef m_nextScene;
    cue::ScriptSceneRef m_exhibitionStart;
    std::string m_chapter = "bronze";
    std::string m_previousChapter;
    std::string m_name = "青銅の保管庫";
    std::string m_briefing = "遺跡を探索し、整備用の歯車を拠点に持ち帰ろう。";
    int m_rewardGold = 5;
    int m_requiredGuards = 1;
    bool m_requiresKey = false;
    CampaignProgress m_entryProgress;
    cue::math::floatTransform m_spawn;
    cue::ItemRow m_sword{};
    cue::ItemRow m_potion{};
    cue::EnemyRow m_enemy{};
    std::string m_swordName;
    std::string m_potionName;
    std::string m_salvageName;
    std::string m_hitNotice;
    std::string_view m_notice;
    RunPhase m_phase = RunPhase::Base;
    RunPanel m_panel = RunPanel::None;
    std::uint32_t m_attempt = 0;
    std::uint32_t m_attackSequence = 0;
    std::uint32_t m_lastHitSound = 0;
    int m_strikeDamage = 0;
    float m_strikeRange = 0.0f;
    int m_hp = 0;
    int m_gold = 0;
    int m_potions = 0;
    int m_experience = 0;
    int m_guardsDefeated = 0;
    float m_attackCooldown = 0.0f;
    float m_powerCooldown = 0.0f;
    bool m_isGuarding = false;
    bool m_ownsSword = false;
    bool m_swordEquipped = false;
    bool m_hasSalvage = false;
    bool m_hasKey = false;
    bool m_isGateOpen = false;
    bool m_retryPending = false;
    bool m_checkpointSaved = false;
    bool m_explorationIntroduced = false;
};
} // namespace game

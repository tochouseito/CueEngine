#include "DungeonRun.h"

#include <algorithm>

#include <Script/Require.h>

namespace game
{
namespace
{
constexpr int k_unarmedAttack = 4;
constexpr int k_potionHeal = 12;
constexpr int k_xpPerLevel = 20;
constexpr int k_maxLevel = 20;
constexpr float k_powerCooldown = 3.0f;
} // namespace

void DungeonRun::load_tables(const cue::ScriptObjectRef &a_base, const cue::TableRef<cue::ItemRow> &a_items,
                             const cue::TableRef<cue::EnemyRow> &a_enemies, const cue::TableRef<cue::ItemNameRow> &a_names,
                             const std::string &a_enemyKey)
{
    (void)cue::script::require(find_object(a_base).try_object());
    const auto items = open_table(a_items);
    m_sword = items.get("short_sword");
    m_potion = items.get("health_potion");
    const auto salvage = items.get("salvage_gear");
    m_enemy = open_table(a_enemies).get(a_enemyKey);
    const auto names = open_table(a_names);
    m_swordName = names.get(m_sword.nameKey).ja;
    m_potionName = names.get(m_potion.nameKey).ja;
    m_salvageName = names.get(salvage.nameKey).ja;
    const auto guard = names.get(m_enemy.nameKey);
    m_hitNotice = guard.ja + "の攻撃を受けた。";
}

void DungeonRun::set_sounds(const cue::AudioRef &a_pickup, const cue::AudioRef &a_swing, const cue::AudioRef &a_hit,
                            const cue::AudioRef &a_hurt, const cue::AudioRef &a_purchase, const cue::AudioRef &a_clear)
{
    m_pickupSound = a_pickup;
    m_swingSound = a_swing;
    m_hitSound = a_hit;
    m_hurtSound = a_hurt;
    m_purchaseSound = a_purchase;
    m_clearSound = a_clear;
}

void DungeonRun::set_scenes(const cue::ScriptSceneRef &a_title, const cue::ScriptSceneRef &a_current,
                            const cue::ScriptSceneRef &a_next, const cue::ScriptSceneRef &a_exhibition)
{
    m_title = a_title;
    m_currentScene = a_current;
    m_nextScene = a_next;
    m_exhibitionStart = a_exhibition;
}

void DungeonRun::set_chapter(const std::string &a_id, const std::string &a_previous, const std::string &a_name,
                             const std::string &a_briefing, bool a_locked)
{
    m_chapter = a_id;
    m_previousChapter = a_previous;
    m_name = a_name;
    m_briefing = a_briefing;
    m_requiresKey = a_locked;
}

void DungeonRun::set_rewards(double a_reward, double a_count)
{
    // Inspector の Number をゲーム内の整数へ変換する前に、範囲を制限する
    m_rewardGold = static_cast<int>(std::clamp(a_reward, 0.0, static_cast<double>(k_maxGold)));
    m_requiredGuards = static_cast<int>(std::clamp(a_count, 1.0, 1'000'000.0));
}

void DungeonRun::load_progress()
{
    m_spawn = transform;
    load_preferences();
    if (!m_previousChapter.empty())
    {
        const auto checkpoint = read_campaign_checkpoint();
        if (checkpoint.status == CheckpointStatus::Ready && checkpoint.progress.lastChapter == m_previousChapter &&
            (checkpoint.isLegacy || checkpoint.progress.nextScene == m_currentScene.id))
        {
            m_entryProgress = checkpoint.progress;
        }
    }
}

bool DungeonRun::apply_ui_action()
{
    const auto action = display_ui();
    if (action == RunAction::None)
    {
        return false;
    }
    apply_action(action);
    return true;
}

void DungeonRun::advance_combat(float a_seconds, bool a_guard)
{
    m_attackCooldown = (std::max)(0.0f, m_attackCooldown - a_seconds);
    m_powerCooldown = (std::max)(0.0f, m_powerCooldown - a_seconds);
    m_isGuarding = a_guard;
}

void DungeonRun::enter_base() noexcept
{
    m_phase = RunPhase::Base;
    notice("拠点で準備しよう。");
}

void DungeonRun::enter_vault() noexcept
{
    m_phase = RunPhase::Exploring;
    notice("保管庫を探索しよう。");
}

bool DungeonRun::can_play() const noexcept
{
    return (m_phase == RunPhase::Base || m_phase == RunPhase::Exploring) &&
           m_panel == RunPanel::None && !is_scene_transitioning() && !m_retryPending;
}

RunCombatState DungeonRun::combat_state() const noexcept
{
    return {m_attempt, m_attackSequence, m_strikeDamage, m_strikeRange, m_enemy.hp, m_enemy.attack,
            static_cast<float>(m_enemy.attackIntervalMs) / 1000.0f,
            m_phase == RunPhase::Exploring && can_play(), m_isGateOpen};
}

void DungeonRun::swing(bool a_isPowerAttack)
{
    const bool isScout = m_entryProgress.hero == HeroClass::Scout;
    const int damage = attack();
    ++m_attackSequence;
    m_strikeDamage = a_isPowerAttack ? damage + damage / 2 : damage;
    m_strikeRange = (isScout ? 1.40f : 1.25f) + (a_isPowerAttack ? 0.22f : 0.0f);
    m_attackCooldown = a_isPowerAttack ? 0.62f : (isScout ? 0.25f : 0.34f);
    play_effect(m_swingSound);
    if (a_isPowerAttack)
    {
        m_powerCooldown = k_powerCooldown;
        notice("強攻撃。");
    }
}

void DungeonRun::take_damage(int a_damage)
{
    if (!combat_state().canFight)
    {
        return;
    }
    if (m_isGuarding)
    {
        const int divisor = m_entryProgress.hero == HeroClass::Vanguard ? 3 : 2;
        a_damage = (std::max)(1, a_damage / divisor);
        notice("防御で受けるダメージを軽減した。");
    }
    else
    {
        notice(m_hitNotice);
    }
    lose_health(a_damage);
}

void DungeonRun::touch_trap(int a_damage)
{
    if (combat_state().canFight)
    {
        notice("床の罠でダメージを受けた。");
        lose_health(a_damage);
    }
}

void DungeonRun::warn_attack() noexcept
{
    notice("強い攻撃が来る。防御するか離れよう。");
}

void DungeonRun::strike_hit()
{
    if (m_lastHitSound != m_attackSequence)
    {
        m_lastHitSound = m_attackSequence;
        play_effect(m_hitSound);
    }
}

void DungeonRun::lose_health(int a_damage)
{
    m_hp = (std::max)(0, m_hp - a_damage);
    play_effect(m_hurtSound);
    if (m_hp == 0)
    {
        m_phase = RunPhase::Defeated;
        m_panel = RunPanel::None;
        m_isGuarding = false;
        notice("開始時の装備で拠点から再挑戦できます。");
        report(0, "DungeonRun.defeated");
    }
}

void DungeonRun::guard_defeated(int a_experience)
{
    if (!combat_state().canFight)
    {
        return;
    }
    ++m_guardsDefeated;
    const int previousMax = max_hp();
    const int award = std::clamp(a_experience, 0, k_maxExperience);
    m_experience = (std::min)(k_maxExperience, m_experience + award);
    const int healthGain = max_hp() - previousMax;
    m_hp += healthGain;
    if (healthGain > 0)
    {
        notice("レベルアップ。体力と攻撃力が上がった。");
    }
    else
    {
        notice("番人を倒し、経験値を得た。");
    }
    report(0, "DungeonRun.guard_defeated");
}

bool DungeonRun::collect_potion()
{
    if (!combat_state().canFight || m_potions >= k_maxPotions)
    {
        return false;
    }
    ++m_potions;
    play_effect(m_pickupSound);
    notice("回復薬を拾った。");
    report(0, "DungeonRun.potion_collected");
    return true;
}

bool DungeonRun::collect_key()
{
    if (!combat_state().canFight || m_hasKey || m_isGateOpen)
    {
        return false;
    }
    m_hasKey = true;
    play_effect(m_pickupSound);
    notice("保管庫の鍵を拾った。扉へ向かおう。");
    report(0, "DungeonRun.key_collected");
    return true;
}

bool DungeonRun::unlock_gate()
{
    if (!combat_state().canFight || m_isGateOpen)
    {
        return false;
    }
    if (!m_hasKey)
    {
        notice("封印扉を開くには保管庫の鍵が必要だ。");
        return false;
    }
    m_hasKey = false;
    m_isGateOpen = true;
    notice("封印扉が開いた。");
    report(0, "DungeonRun.gate_opened");
    return true;
}

bool DungeonRun::collect_salvage()
{
    if (!combat_state().canFight || m_hasSalvage)
    {
        return false;
    }
    if (m_guardsDefeated < m_requiredGuards || (m_requiresKey && !m_isGateOpen))
    {
        return false;
    }
    m_hasSalvage = true;
    play_effect(m_pickupSound);
    notice("部品を回収した。");
    report(0, "DungeonRun.salvage_collected");
    return true;
}

void DungeonRun::reset_run()
{
    ++m_attempt;
    m_phase = RunPhase::Base;
    m_panel = RunPanel::None;
    m_attackSequence = 0;
    m_lastHitSound = 0;
    m_strikeDamage = 0;
    m_strikeRange = 0.0f;
    m_gold = m_entryProgress.gold;
    m_potions = m_entryProgress.potions;
    m_experience = m_entryProgress.experience;
    m_hp = max_hp();
    m_guardsDefeated = 0;
    m_attackCooldown = 0.0f;
    m_powerCooldown = 0.0f;
    m_isGuarding = false;
    m_ownsSword = m_entryProgress.ownsSword;
    m_swordEquipped = m_entryProgress.swordEquipped;
    m_hasSalvage = false;
    m_hasKey = false;
    m_isGateOpen = false;
    m_retryPending = false;
    m_checkpointSaved = false;
    m_explorationIntroduced = false;
    notice("拠点で準備しよう。");
}

OpeningGuide DungeonRun::opening_guide() const noexcept
{
    if (!m_previousChapter.empty() || m_explorationIntroduced ||
        (m_phase != RunPhase::Base && m_phase != RunPhase::Exploring))
    {
        return OpeningGuide::None;
    }
    if (!m_ownsSword)
    {
        return OpeningGuide::BuySword;
    }
    if (!m_swordEquipped)
    {
        return OpeningGuide::EquipSword;
    }
    return m_phase == RunPhase::Base ? OpeningGuide::Explore : OpeningGuide::None;
}

void DungeonRun::handle_input()
{
    const bool escape = input_button_pressed("ReturnToTitle");
    const bool enter = input_button_pressed("NewCampaign");
    const bool settings = input_button_pressed("Settings");
    if (m_panel == RunPanel::ConfirmTitle)
    {
        if (enter)
        {
            apply_action(RunAction::ReturnToTitle);
        }
        else if (escape)
        {
            apply_action(RunAction::BackToPause);
        }
        return;
    }
    if (m_panel == RunPanel::PauseSettings || m_panel == RunPanel::Settings)
    {
        if (escape || settings)
        {
            apply_action(m_panel == RunPanel::PauseSettings ? RunAction::BackToPause : RunAction::Close);
        }
        return;
    }
    if (m_panel == RunPanel::Pause)
    {
        if (escape)
        {
            apply_action(RunAction::Resume);
        }
        else if (settings)
        {
            apply_action(RunAction::OpenPauseSettings);
        }
        return;
    }
    if (m_phase == RunPhase::Cleared || m_phase == RunPhase::Defeated)
    {
        if (escape && can_return_to_title())
        {
            apply_action(RunAction::ReturnToTitle);
        }
        else if (m_phase == RunPhase::Defeated && input_button_pressed("Retry"))
        {
            apply_action(RunAction::Retry);
        }
        else if (enter && m_phase == RunPhase::Cleared && m_checkpointSaved && m_panel != RunPanel::Credits)
        {
            apply_action(m_nextScene.id.empty() ? RunAction::Credits : RunAction::NextDungeon);
        }
        return;
    }
    if (escape)
    {
        apply_action(m_panel == RunPanel::None ? RunAction::Pause : RunAction::Close);
        return;
    }
    if (settings)
    {
        apply_action(RunAction::Settings);
        return;
    }
    if (m_phase == RunPhase::Briefing)
    {
        if (enter)
        {
            apply_action(RunAction::Begin);
        }
        else if (m_previousChapter.empty() && input_button_pressed("SelectScout"))
        {
            apply_action(RunAction::ChooseScout);
        }
        return;
    }
    if (enter && m_panel == RunPanel::Shop && opening_guide() == OpeningGuide::BuySword)
    {
        apply_action(RunAction::BuySword);
        return;
    }
    if (enter && m_panel == RunPanel::Inventory && opening_guide() == OpeningGuide::EquipSword)
    {
        apply_action(RunAction::EquipSword);
        return;
    }
    if (input_button_pressed("Inventory"))
    {
        apply_action(m_panel == RunPanel::Inventory ? RunAction::Close : RunAction::Inventory);
    }
    if (m_phase == RunPhase::Base && input_button_pressed("Shop"))
    {
        apply_action(m_panel == RunPanel::Shop ? RunAction::Close : RunAction::Shop);
    }
    if (m_phase == RunPhase::Base && input_button_pressed("Talk"))
    {
        apply_action(m_panel == RunPanel::Talk ? RunAction::Close : RunAction::Talk);
    }
    if ((m_panel == RunPanel::None || m_panel == RunPanel::Inventory) && input_button_pressed("UsePotion"))
    {
        apply_action(RunAction::UsePotion);
    }
}

void DungeonRun::apply_action(RunAction a_action)
{
    if (apply_preference(a_action))
    {
        return;
    }
    switch (a_action)
    {
    case RunAction::ChooseScout:
    case RunAction::Begin:
        if (m_phase == RunPhase::Briefing)
        {
            if (m_previousChapter.empty())
            {
                m_entryProgress.hero = a_action == RunAction::ChooseScout ? HeroClass::Scout : HeroClass::Vanguard;
            }
            m_hp = max_hp();
            m_phase = RunPhase::Base;
            notice("拠点で準備しよう。");
        }
        break;
    case RunAction::Inventory:
        m_panel = RunPanel::Inventory;
        break;
    case RunAction::Shop:
        if (m_phase == RunPhase::Base)
        {
            m_panel = RunPanel::Shop;
        }
        break;
    case RunAction::Settings:
        m_panel = RunPanel::Settings;
        break;
    case RunAction::Talk:
        m_panel = RunPanel::Talk;
        break;
    case RunAction::Pause:
    case RunAction::BackToPause:
        m_panel = RunPanel::Pause;
        break;
    case RunAction::OpenPauseSettings:
        m_panel = RunPanel::PauseSettings;
        break;
    case RunAction::ConfirmTitle:
        m_panel = RunPanel::ConfirmTitle;
        break;
    case RunAction::Resume:
    case RunAction::Close:
        m_panel = RunPanel::None;
        break;
    case RunAction::BuySword:
        if (m_phase == RunPhase::Base && !m_ownsSword && m_gold >= m_sword.price)
        {
            m_gold -= m_sword.price;
            m_ownsSword = true;
            play_effect(m_purchaseSound);
            notice("剣を購入した。所持品から装備できる。");
            report(0, "DungeonRun.sword_purchased");
        }
        break;
    case RunAction::BuyPotion:
        if (m_phase == RunPhase::Base && m_potions < k_maxPotions && m_gold >= m_potion.price)
        {
            m_gold -= m_potion.price;
            ++m_potions;
            play_effect(m_purchaseSound);
            notice("回復薬を購入した。");
        }
        break;
    case RunAction::EquipSword:
        if (m_ownsSword && !m_swordEquipped)
        {
            m_swordEquipped = true;
            notice("剣を装備した。");
            report(0, "DungeonRun.sword_equipped");
        }
        break;
    case RunAction::UsePotion:
        if (m_potions > 0 && m_hp > 0 && m_hp < max_hp())
        {
            --m_potions;
            m_hp = (std::min)(max_hp(), m_hp + k_potionHeal);
            notice("体力が回復した。");
        }
        break;
    case RunAction::Retry:
        begin_retry();
        break;
    case RunAction::SaveProgress:
        save_clear_checkpoint();
        break;
    case RunAction::NextDungeon:
        if (m_phase == RunPhase::Cleared && m_checkpointSaved && !m_nextScene.id.empty())
        {
            switch_scene(m_nextScene);
        }
        break;
    case RunAction::Credits:
        if (m_phase == RunPhase::Cleared && m_checkpointSaved && m_nextScene.id.empty())
        {
            m_panel = RunPanel::Credits;
            report(0, "DungeonRun.ending_shown");
        }
        break;
    case RunAction::ExhibitionRestart:
        if (is_exhibition() && !m_exhibitionStart.id.empty())
        {
            switch_scene(m_exhibitionStart);
            report(0, "DungeonRun.exhibition_restart");
        }
        break;
    case RunAction::ReturnToTitle:
        if (can_return_to_title())
        {
            switch_scene(m_title);
        }
        break;
    default:
        break;
    }
}

void DungeonRun::play_effect(const cue::AudioRef &a_clip) const
{
    if (!a_clip.id.empty())
    {
        play_sound(a_clip);
    }
}

void DungeonRun::save_clear_checkpoint()
{
    if (m_phase != RunPhase::Cleared || m_checkpointSaved)
    {
        return;
    }
    if (!can_save_checkpoint())
    {
        notice("タイトルからこの章へ進むと攻略を保存できます。");
        return;
    }

    const CampaignProgress progress{m_entryProgress.clearedDungeons + 1, (std::min)(k_maxGold, m_gold + m_rewardGold),
        m_potions, m_ownsSword, m_swordEquipped, m_experience, m_entryProgress.hero, m_chapter, m_nextScene.id};
    if (!write_campaign_checkpoint(progress))
    {
        notice("攻略を保存できません。保存を再試行してください。");
        report(1, "DungeonRun.checkpoint_save_failed");
        return;
    }
    m_gold = progress.gold;
    m_checkpointSaved = true;
    play_effect(m_clearSound);
    if (m_nextScene.id.empty())
    {
        notice("最終保管庫を踏破し、攻略を保存しました。");
        report(0, "DungeonRun.campaign_complete");
    }
    else
    {
        notice("攻略を保存し、次の保管庫を解放しました。");
        report(0, "DungeonRun.next_vault_unlocked");
    }
}

bool DungeonRun::can_return_to_title() const noexcept
{
    return !m_title.id.empty() && (m_phase != RunPhase::Cleared || m_checkpointSaved || !can_save_checkpoint());
}

bool DungeonRun::can_save_checkpoint() const noexcept
{
    return is_chapter_key(m_chapter) && m_chapter != m_previousChapter && !m_currentScene.id.empty() &&
           m_currentScene.id != m_nextScene.id &&
           (m_previousChapter.empty() || m_entryProgress.lastChapter == m_previousChapter);
}

void DungeonRun::begin_retry()
{
    if (m_phase != RunPhase::Defeated)
    {
        return;
    }
    cue::math::floatTransform aligned = transform;
    aligned.position.x = m_spawn.position.x;
    transform.set(aligned);
    m_retryPending = true;
}

RunAction DungeonRun::display_ui() const
{
    RunUiView view{};
    view.phase = m_phase;
    view.panel = m_panel;
    view.atBase = m_phase == RunPhase::Base;
    view.hp = m_hp;
    view.maxHp = max_hp();
    view.gold = m_gold;
    view.potions = m_potions;
    view.swordPrice = m_sword.price;
    view.potionPrice = m_potion.price;
    view.attack = attack();
    view.level = level();
    view.experience = m_experience;
    view.chapterReward = m_rewardGold;
    view.guardsDefeated = m_guardsDefeated;
    view.guardsRemaining = (std::max)(0, m_requiredGuards - m_guardsDefeated);
    view.ownsSword = m_ownsSword;
    view.swordEquipped = m_swordEquipped;
    view.hasSalvage = m_hasSalvage;
    view.isFinalDungeon = m_nextScene.id.empty();
    view.isCheckpointSaved = m_checkpointSaved;
    view.canSaveCheckpoint = can_save_checkpoint();
    view.canReturnToTitle = can_return_to_title();
    view.isFirstDungeon = m_previousChapter.empty();
    view.hasKey = m_hasKey;
    view.awaitsGate = m_requiresKey && !m_isGateOpen;
    view.isGuarding = m_isGuarding;
    view.isPowerReady = m_powerCooldown == 0.0f;
    view.canRestartExhibition = is_exhibition() && !m_exhibitionStart.id.empty();
    view.openingGuide = opening_guide();
    view.hero = m_entryProgress.hero;
    view.dungeonName = m_name;
    view.briefing = m_briefing;
    view.objective = m_requiresKey
        ? "封印扉を開き、奥の守護者を倒そう。"
        : "番人を倒し、歯車を回収しよう。";
    view.swordName = m_swordName;
    view.potionName = m_potionName;
    view.salvageName = m_salvageName;
    view.notice = m_notice;
    if (did_scene_transition_fail())
    {
        view.notice = "画面を読み込めませんでした。再試行してください。";
    }
    return draw_run_ui(view);
}

void DungeonRun::notice(std::string_view a_text) noexcept
{
    m_notice = a_text;
}

int DungeonRun::attack() const noexcept
{
    const int weaponDamage = m_swordEquipped ? m_sword.attack : k_unarmedAttack;
    return weaponDamage + (level() - 1) * 2;
}

int DungeonRun::level() const noexcept
{
    return (std::min)(k_maxLevel, 1 + m_experience / k_xpPerLevel);
}

int DungeonRun::max_hp() const noexcept
{
    const int base = m_entryProgress.hero == HeroClass::Vanguard ? 30 : 22;
    return base + (level() - 1) * 3;
}
} // namespace game

#include "DungeonUi.h"

#include <algorithm>
#include <string>

namespace game
{
namespace
{
/// @brief 表の項目名が長くても UI の上限内で描画し、UTF-8 の文字の途中で分割しない
std::string display_line(std::string_view a_text)
{
    constexpr std::size_t k_maxLineBytes = 240;
    const bool clipped = a_text.size() > k_maxLineBytes;
    if (clipped)
    {
        std::size_t end = k_maxLineBytes - 3;
        while (end > 0 && (static_cast<unsigned char>(a_text[end]) & 0xC0u) == 0x80u)
        {
            --end;
        }
        a_text = a_text.substr(0, end);
    }
    std::string line(a_text);
    if (clipped)
    {
        line += "...";
    }
    std::replace(line.begin(), line.end(), '\r', ' ');
    std::replace(line.begin(), line.end(), '\n', ' ');
    return line;
}
} // namespace

void DungeonUiBehaviour::switch_scene(const cue::ScriptSceneRef &a_target)
{
    const auto status = m_sceneTransition.status();
    if (status == cue::ScriptRequestStatus::Loading || status == cue::ScriptRequestStatus::Ready)
    {
        return;
    }
    const auto previousScene = cue::script::require(game_object().scene_instance());
    m_sceneTransition = load_scene_async(a_target, [this, previousScene](cue::ScriptSceneInstance)
    {
        cue::script::require(game_object().unload_scene(previousScene));
    }, [this](const cue::Error &a_error)
    {
        report(1, a_error.operation);
    });
}

bool DungeonUiBehaviour::draw_scene_transition() const
{
    const auto status = m_sceneTransition.status();
    if (status == cue::ScriptRequestStatus::Loading)
    {
        ui_label({0.30f, 0.44f, 0.40f, 0.10f}, "読み込み中…");
    }
    // Ready の通知後も遷移元は更新境界まで残るため、同じ Scene に二度入力を渡さない
    return is_scene_transitioning();
}

bool DungeonUiBehaviour::is_scene_transitioning() const noexcept
{
    const auto status = m_sceneTransition.status();
    return status == cue::ScriptRequestStatus::Loading || status == cue::ScriptRequestStatus::Ready;
}

bool DungeonUiBehaviour::did_scene_transition_fail() const noexcept
{
    return m_sceneTransition.status() == cue::ScriptRequestStatus::Failed;
}

void DungeonUiBehaviour::load_preferences()
{
    m_isExhibition = is_exhibition_mode();
    m_audio = read_audio_preferences();
    set_audio_volume(cue::ScriptAudioBus::Master, static_cast<float>(m_audio.master) / 100.0f);
    set_audio_volume(cue::ScriptAudioBus::Bgm, static_cast<float>(m_audio.bgm) / 100.0f);
    set_audio_volume(cue::ScriptAudioBus::Sfx, static_cast<float>(m_audio.sfx) / 100.0f);
}

bool DungeonUiBehaviour::apply_preference(RunAction a_action)
{
    constexpr int k_volumeStep = 10;
    switch (a_action)
    {
    case RunAction::LowerMaster:
    case RunAction::RaiseMaster:
        change_volume(cue::ScriptAudioBus::Master, m_audio.master,
                      a_action == RunAction::LowerMaster ? -k_volumeStep : k_volumeStep);
        break;
    case RunAction::LowerBgm:
    case RunAction::RaiseBgm:
        change_volume(cue::ScriptAudioBus::Bgm, m_audio.bgm,
                      a_action == RunAction::LowerBgm ? -k_volumeStep : k_volumeStep);
        break;
    case RunAction::LowerSfx:
    case RunAction::RaiseSfx:
        change_volume(cue::ScriptAudioBus::Sfx, m_audio.sfx,
                      a_action == RunAction::LowerSfx ? -k_volumeStep : k_volumeStep);
        break;
    default:
        return false;
    }
    return true;
}

void DungeonUiBehaviour::change_volume(cue::ScriptAudioBus a_bus, int &a_volume, int a_delta)
{
    const int changed = std::clamp(a_volume + a_delta, 0, 100);
    set_audio_volume(a_bus, static_cast<float>(changed) / 100.0f);
    a_volume = changed;
    m_preferenceSaveFailed = !write_audio_preferences(m_audio);
}

RunAction DungeonUiBehaviour::draw_options(RunAction a_back) const
{
    auto result = RunAction::None;
    const auto offer = [&](cue::GameUiRect a_rect, std::string_view a_text, RunAction a_action)
    {
        if (ui_button(a_rect, a_text))
        {
            result = a_action;
        }
    };
    ui_label({0.14f, 0.125f, 0.72f, 0.072f}, "音量設定");
    const auto volume = [&](float a_y, std::string_view a_name, int a_value, RunAction a_down, RunAction a_up)
    {
        ui_label({0.14f, a_y, 0.49f, 0.064f}, std::string(a_name) + " " + std::to_string(a_value) + "%");
        if (a_value > 0)
        {
            offer({0.66f, a_y, 0.09f, 0.064f}, "-", a_down);
        }
        if (a_value < 100)
        {
            offer({0.77f, a_y, 0.09f, 0.064f}, "+", a_up);
        }
    };
    volume(0.21f, "全体", m_audio.master, RunAction::LowerMaster, RunAction::RaiseMaster);
    volume(0.285f, "音楽", m_audio.bgm, RunAction::LowerBgm, RunAction::RaiseBgm);
    volume(0.36f, "効果音", m_audio.sfx, RunAction::LowerSfx, RunAction::RaiseSfx);
    offer({0.14f, 0.445f, 0.27f, 0.072f}, "戻る [Esc]", a_back);
    if (m_preferenceSaveFailed)
    {
        ui_label({0.14f, 0.525f, 0.72f, 0.062f}, "音量設定を保存できませんでした。");
    }
    return result;
}

RunAction DungeonUiBehaviour::draw_run_ui(const RunUiView &a_view) const
{
    auto action = RunAction::None;
    // ボタンの Click は表示した Frame の情報と照合されるため、描画順を揃えて操作だけを返す
    const auto offer = [&](cue::GameUiRect a_rect, std::string_view a_text, RunAction a_action)
    {
        if (ui_button(a_rect, a_text))
        {
            action = a_action;
        }
    };
    const auto label = [&](cue::GameUiRect a_rect, std::string_view a_text)
    {
        ui_label(a_rect, display_line(a_text));
    };

    if (a_view.panel == RunPanel::Settings || a_view.panel == RunPanel::PauseSettings)
    {
        return draw_options(a_view.panel == RunPanel::PauseSettings ? RunAction::BackToPause : RunAction::Close);
    }
    if (a_view.panel == RunPanel::Pause || a_view.panel == RunPanel::ConfirmTitle)
    {
        if (a_view.panel == RunPanel::ConfirmTitle)
        {
            ui_label({0.18f, 0.24f, 0.64f, 0.09f}, "タイトルに戻りますか？");
            ui_label({0.18f, 0.35f, 0.64f, 0.07f},
                     "挑戦を終了します。最後の記録は残ります。");
            offer({0.18f, 0.46f, 0.30f, 0.075f}, "戻る [Esc]", RunAction::BackToPause);
            offer({0.52f, 0.46f, 0.30f, 0.075f}, "戻る [Enter]", RunAction::ReturnToTitle);
            if (did_scene_transition_fail())
            {
                label({0.18f, 0.57f, 0.64f, 0.065f}, a_view.notice);
            }
            return action;
        }
        ui_label({0.30f, 0.22f, 0.40f, 0.10f}, "ポーズ");
        offer({0.30f, 0.36f, 0.40f, 0.075f}, "再開 [Esc]", RunAction::Resume);
        offer({0.30f, 0.46f, 0.40f, 0.075f}, "設定 [Tab]", RunAction::OpenPauseSettings);
        if (a_view.canRestartExhibition)
        {
            offer({0.30f, 0.56f, 0.40f, 0.075f},
                  "次の方 [F9]", RunAction::ExhibitionRestart);
        }
        else if (a_view.canReturnToTitle)
        {
            offer({0.30f, 0.56f, 0.40f, 0.075f}, "タイトルに戻る", RunAction::ConfirmTitle);
        }
        return action;
    }
    if (a_view.phase == RunPhase::Briefing)
    {
        label({0.14f, 0.13f, 0.72f, 0.075f}, a_view.dungeonName);
        label({0.14f, 0.215f, 0.72f, 0.068f}, a_view.briefing);
        label({0.14f, 0.293f, 0.72f, 0.068f}, a_view.objective);
        if (a_view.isFirstDungeon)
        {
            offer({0.14f, 0.383f, 0.34f, 0.068f}, "剣士 [Enter]", RunAction::Begin);
            offer({0.52f, 0.383f, 0.34f, 0.068f}, "斥候 [2]", RunAction::ChooseScout);
            ui_label({0.14f, 0.463f, 0.34f, 0.059f}, "高い体力と防御");
            ui_label({0.52f, 0.463f, 0.34f, 0.059f}, "移動と攻撃が速い");
        }
        else
        {
            offer({0.14f, 0.383f, 0.34f, 0.068f}, "出発 [Enter]", RunAction::Begin);
        }
        ui_label({0.14f, 0.54f, 0.72f, 0.064f}, "移動 [WASD] / 攻撃 [左クリック]");
        ui_label({0.14f, 0.61f, 0.72f, 0.064f}, "防御 [右ボタン長押し] / 強攻撃 [ホイール押し込み]");
        return action;
    }
    if (a_view.panel == RunPanel::Credits)
    {
        ui_label({0.20f, 0.22f, 0.60f, 0.085f}, "ダンジョン");
        ui_label({0.20f, 0.32f, 0.60f, 0.073f},
                 "保管庫は静けさを取り戻し、拠点に平穏が戻った。");
        ui_label({0.20f, 0.41f, 0.60f, 0.07f}, "制作エンジン CueEngine");
        if (a_view.canRestartExhibition)
        {
            offer({0.20f, 0.56f, 0.32f, 0.075f},
                  "次の方 [F9]", RunAction::ExhibitionRestart);
        }
        else
        {
            offer({0.20f, 0.56f, 0.32f, 0.075f}, "タイトル [Esc]", RunAction::ReturnToTitle);
        }
        if (did_scene_transition_fail())
        {
            label({0.20f, 0.66f, 0.60f, 0.065f}, a_view.notice);
        }
        return action;
    }

    if (a_view.phase == RunPhase::Cleared || a_view.phase == RunPhase::Defeated)
    {
        const bool cleared = a_view.phase == RunPhase::Cleared;
        const auto result = a_view.isFinalDungeon && a_view.isCheckpointSaved
            ? "キャンペーン踏破"
            : "ダンジョン踏破";
        label({0.17f, 0.13f, 0.66f, 0.075f}, a_view.dungeonName);
        ui_label({0.17f, 0.222f, 0.66f, 0.075f}, cleared ? result : "敗北");
        label({0.17f, 0.315f, 0.66f, 0.065f}, a_view.notice);
        if (cleared)
        {
            const auto stats = "撃破 " + std::to_string(a_view.guardsDefeated) +
                "  /  報酬 " + std::to_string(a_view.chapterReward) + " 金貨" +
                "  /  レベル " + std::to_string(a_view.level);
            label({0.17f, 0.39f, 0.66f, 0.065f}, stats);
        }
        if (cleared && a_view.canSaveCheckpoint && !a_view.isCheckpointSaved)
        {
            offer({0.17f, 0.50f, 0.30f, 0.073f}, "保存を再試行", RunAction::SaveProgress);
        }
        if (a_view.canRestartExhibition)
        {
            offer({0.53f, 0.50f, 0.30f, 0.073f},
                  "次の方 [F9]", RunAction::ExhibitionRestart);
        }
        else if (a_view.canReturnToTitle)
        {
            offer({0.53f, 0.50f, 0.30f, 0.073f}, "タイトル [Esc]", RunAction::ReturnToTitle);
        }
        if (!cleared)
        {
            offer({0.17f, 0.50f, 0.30f, 0.073f}, "再挑戦 [R]", RunAction::Retry);
        }
        if (cleared && a_view.isCheckpointSaved)
        {
            if (a_view.isFinalDungeon)
            {
                offer({0.17f, 0.50f, 0.33f, 0.073f}, "エンディング [Enter]", RunAction::Credits);
            }
            else
            {
                offer({0.17f, 0.50f, 0.33f, 0.073f}, "次の保管庫 [Enter]", RunAction::NextDungeon);
            }
        }
        return action;
    }

    ui_label({0.03f, 0.03f, 0.28f, 0.06f}, "体力 " + std::to_string(a_view.hp) + "/" + std::to_string(a_view.maxHp));
    ui_bar({0.03f, 0.095f, 0.28f, 0.022f},
           std::clamp(static_cast<float>(a_view.hp) / static_cast<float>((std::max)(1, a_view.maxHp)), 0.0f, 1.0f));
    label({0.34f, 0.03f, 0.32f, 0.06f},
          std::string(a_view.hero == HeroClass::Vanguard ? "剣士" : "斥候") +
              " レベル " + std::to_string(a_view.level));
    ui_label({0.69f, 0.03f, 0.28f, 0.06f}, "所持金 " + std::to_string(a_view.gold) + " 金貨");

    offer({0.03f, 0.131f, 0.21f, 0.062f}, "所持品 [I]", RunAction::Inventory);
    if (a_view.atBase)
    {
        offer({0.27f, 0.131f, 0.20f, 0.062f}, "店 [E]", RunAction::Shop);
        offer({0.50f, 0.131f, 0.20f, 0.062f}, "会話 [F]", RunAction::Talk);
    }
    offer({0.73f, 0.131f, 0.24f, 0.062f}, "ポーズ [Esc]", RunAction::Pause);
    if (a_view.panel == RunPanel::None)
    {
        // 戦闘中は画面中央の番人と通路を隠さないよう、操作と進行を両側に置く
        ui_label({0.03f, 0.207f, 0.30f, 0.062f}, "移動 [WASD]");
        ui_label({0.03f, 0.279f, 0.30f, 0.062f}, "攻撃 [左クリック]");
        ui_label({0.03f, 0.351f, 0.32f, 0.062f},
                 a_view.isGuarding ? "防御中" : "防御 [右ボタン長押し]");
        ui_label({0.03f, 0.423f, 0.32f, 0.062f},
                 a_view.isPowerReady ? "強攻撃 [中クリック]" : "強攻撃 回復中");
        label({0.03f, 0.495f, 0.30f, 0.062f}, std::string(a_view.potionName) + " ×" +
              std::to_string(a_view.potions) + " [H]");
        auto goal = std::string("歯車を回収する");
        std::string_view detail = a_view.notice;
        if (a_view.hasSalvage)
        {
            goal = "拠点に帰る";
        }
        else if (a_view.openingGuide == OpeningGuide::BuySword)
        {
            goal = a_view.atBase ? "1/3 店を開く [E]"
                                 : "1/3 拠点に戻る";
            detail = "短剣を購入する";
        }
        else if (a_view.openingGuide == OpeningGuide::EquipSword)
        {
            goal = "2/3 所持品 [I]";
            detail = "短剣を装備する";
        }
        else if (a_view.openingGuide == OpeningGuide::Explore)
        {
            goal = "3/3 探索へ [W]";
            detail = "北の入口から出発";
        }
        else if (a_view.awaitsGate)
        {
            goal = a_view.hasKey ? "封印扉を開く"
                                 : "保管庫の鍵を探す";
        }
        else if (a_view.guardsRemaining > 0)
        {
            goal = "残りの番人 " + std::to_string(a_view.guardsRemaining);
        }
        label({0.67f, 0.207f, 0.30f, 0.062f}, a_view.dungeonName);
        label({0.67f, 0.279f, 0.30f, 0.062f}, goal);
        if (!detail.empty())
        {
            label({0.67f, 0.351f, 0.30f, 0.066f}, detail);
        }
        return action;
    }

    offer({0.74f, 0.284f, 0.17f, 0.064f}, "閉じる [Esc]", RunAction::Close);
    switch (a_view.panel)
    {
    case RunPanel::None:
        break;
    case RunPanel::Inventory:
        ui_label({0.09f, 0.284f, 0.64f, 0.064f}, "所持品");
        if (a_view.ownsSword)
        {
            label({0.09f, 0.355f, 0.57f, 0.064f}, a_view.swordName);
            if (a_view.swordEquipped)
            {
                ui_label({0.67f, 0.355f, 0.24f, 0.064f}, "装備中");
            }
            else
            {
                const auto equip = a_view.openingGuide == OpeningGuide::EquipSword
                    ? "装備 [Enter]" : "装備する";
                offer({0.67f, 0.355f, 0.24f, 0.064f}, equip, RunAction::EquipSword);
            }
        }
        else
        {
            ui_label({0.09f, 0.355f, 0.82f, 0.064f}, "武器なし");
        }
        label({0.09f, 0.426f, 0.57f, 0.064f}, std::string(a_view.potionName) + " ×" + std::to_string(a_view.potions));
        if (a_view.potions > 0 && a_view.hp < a_view.maxHp)
        {
            offer({0.67f, 0.426f, 0.24f, 0.064f}, "使う [H]", RunAction::UsePotion);
        }
        if (a_view.hasSalvage)
        {
            label({0.09f, 0.497f, 0.82f, 0.064f}, std::string(a_view.salvageName) + " ×1");
        }
        ui_label({0.09f, 0.568f, 0.82f, 0.064f},
                 "攻撃力 " + std::to_string(a_view.attack) +
                 "  /  経験値 " + std::to_string(a_view.experience));
        break;
    case RunPanel::Shop:
        ui_label({0.09f, 0.284f, 0.64f, 0.064f}, "拠点の店");
        label({0.09f, 0.355f, 0.57f, 0.064f}, a_view.swordName);
        if (a_view.ownsSword)
        {
            ui_label({0.67f, 0.355f, 0.24f, 0.064f}, "購入済み");
        }
        else
        {
            auto buy = "購入 " + std::to_string(a_view.swordPrice) + " 金貨";
            if (a_view.openingGuide == OpeningGuide::BuySword)
            {
                buy += " [Enter]";
            }
            offer({0.67f, 0.355f, 0.24f, 0.064f}, buy, RunAction::BuySword);
        }
        label({0.09f, 0.426f, 0.57f, 0.064f}, a_view.potionName);
        offer({0.67f, 0.426f, 0.24f, 0.064f},
              "購入 " + std::to_string(a_view.potionPrice) + " 金貨", RunAction::BuyPotion);
        break;
    case RunPanel::Settings:
    case RunPanel::Pause:
    case RunPanel::PauseSettings:
    case RunPanel::ConfirmTitle:
    case RunPanel::Credits:
        break;
    case RunPanel::Talk:
        ui_label({0.09f, 0.284f, 0.64f, 0.064f}, "拠点の番人");
        ui_label({0.09f, 0.355f, 0.82f, 0.064f},
                 "遺跡の歯車を見つけて、ここへ持ち帰ってくれ。");
        ui_label({0.09f, 0.426f, 0.82f, 0.064f},
                 "出かける前に剣を装備し、回復薬も持っていくといい。");
        break;
    }

    if (a_view.panel == RunPanel::Inventory && a_view.openingGuide == OpeningGuide::Explore)
    {
        ui_label({0.09f, 0.645f, 0.82f, 0.066f},
                 "閉じて [Esc] 北の入口へ [W]");
    }
    else if (a_view.panel == RunPanel::Shop && a_view.openingGuide == OpeningGuide::EquipSword)
    {
        ui_label({0.09f, 0.572f, 0.82f, 0.066f},
                 "所持品 [I] を開いて短剣を装備");
    }
    else if (!a_view.notice.empty())
    {
        const float y = a_view.panel == RunPanel::Inventory ? 0.645f : 0.572f;
        label({0.03f, y, 0.94f, 0.066f}, a_view.notice);
    }
    return action;
}

} // namespace game

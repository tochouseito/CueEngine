    // ボタンの押下判定は前に描画した順序と照合する。状態の変更は描画を終えてから行う
    private RunAction selectedAction;

    private void OfferRunAction(float x, float y, float width, float height, string text, RunAction action)
    {
        if (Button(x, y, width, height, text))
        {
            selectedAction = action;
        }
    }

    private void RunLabel(float x, float y, float width, float height, string text)
    {
        Label(x, y, width, height, UiLine(text, 240));
    }

    private RunAction DrawRunUi()
    {
        selectedAction = RunAction.None;
        var canRestartExhibition = IsExhibition() && exhibitionStart.Id != "";
        var message = DidSceneTransitionFail() ? "画面を読み込めませんでした。再試行してください。" : notice;

        if (panel == RunPanel.Settings || panel == RunPanel.PauseSettings)
        {
            return DrawOptions(panel == RunPanel.PauseSettings ? RunAction.BackToPause : RunAction.Close);
        }
        if (panel == RunPanel.Pause || panel == RunPanel.ConfirmTitle)
        {
            if (panel == RunPanel.ConfirmTitle)
            {
                Label(0.18f, 0.24f, 0.64f, 0.09f, "タイトルに戻りますか？");
                Label(0.18f, 0.35f, 0.64f, 0.07f, "挑戦を終了します。最後の記録は残ります。");
                OfferRunAction(0.18f, 0.46f, 0.30f, 0.075f, "戻る [Esc]", RunAction.BackToPause);
                OfferRunAction(0.52f, 0.46f, 0.30f, 0.075f, "戻る [Enter]", RunAction.ReturnToTitle);
                if (DidSceneTransitionFail())
                {
                    RunLabel(0.18f, 0.57f, 0.64f, 0.065f, message);
                }
                return selectedAction;
            }
            Label(0.30f, 0.22f, 0.40f, 0.10f, "ポーズ");
            OfferRunAction(0.30f, 0.36f, 0.40f, 0.075f, "再開 [Esc]", RunAction.Resume);
            OfferRunAction(0.30f, 0.46f, 0.40f, 0.075f, "設定 [Tab]", RunAction.OpenPauseSettings);
            if (canRestartExhibition)
            {
                OfferRunAction(0.30f, 0.56f, 0.40f, 0.075f, "次の方 [F9]", RunAction.ExhibitionRestart);
            }
            else if (CanReturnToTitle())
            {
                OfferRunAction(0.30f, 0.56f, 0.40f, 0.075f, "タイトルに戻る", RunAction.ConfirmTitle);
            }
            return selectedAction;
        }
        if (phase == RunPhase.Briefing)
        {
            var objective = requiresKey ? "封印扉を開き、奥の守護者を倒そう。" : "番人を倒し、歯車を回収しよう。";
            RunLabel(0.14f, 0.13f, 0.72f, 0.075f, nameJa);
            RunLabel(0.14f, 0.215f, 0.72f, 0.068f, briefJa);
            RunLabel(0.14f, 0.293f, 0.72f, 0.068f, objective);
            if (previousChapter == "")
            {
                OfferRunAction(0.14f, 0.383f, 0.34f, 0.068f, "剣士 [Enter]", RunAction.Begin);
                OfferRunAction(0.52f, 0.383f, 0.34f, 0.068f, "斥候 [2]", RunAction.ChooseScout);
                Label(0.14f, 0.463f, 0.34f, 0.059f, "高い体力と防御");
                Label(0.52f, 0.463f, 0.34f, 0.059f, "移動と攻撃が速い");
            }
            else
            {
                OfferRunAction(0.14f, 0.383f, 0.34f, 0.068f, "出発 [Enter]", RunAction.Begin);
            }
            Label(0.14f, 0.54f, 0.72f, 0.064f, "移動 [WASD] / 攻撃 [左クリック]");
            Label(0.14f, 0.61f, 0.72f, 0.064f, "防御 [右ボタン長押し] / 強攻撃 [ホイール押し込み]");
            return selectedAction;
        }
        if (panel == RunPanel.Credits)
        {
            Label(0.20f, 0.22f, 0.60f, 0.085f, "ダンジョン");
            Label(0.20f, 0.32f, 0.60f, 0.073f, "保管庫は静けさを取り戻し、拠点に平穏が戻った。");
            Label(0.20f, 0.41f, 0.60f, 0.07f, "制作エンジン CueEngine");
            if (canRestartExhibition)
            {
                OfferRunAction(0.20f, 0.56f, 0.32f, 0.075f, "次の方 [F9]", RunAction.ExhibitionRestart);
            }
            else
            {
                OfferRunAction(0.20f, 0.56f, 0.32f, 0.075f, "タイトル [Esc]", RunAction.ReturnToTitle);
            }
            if (DidSceneTransitionFail())
            {
                RunLabel(0.20f, 0.66f, 0.60f, 0.065f, message);
            }
            return selectedAction;
        }

        if (phase == RunPhase.Cleared || phase == RunPhase.Defeated)
        {
            var cleared = phase == RunPhase.Cleared;
            var result = nextScene.Id == "" && checkpointSaved
                ? "キャンペーン踏破"
                : "ダンジョン踏破";
            RunLabel(0.17f, 0.13f, 0.66f, 0.075f, nameJa);
            Label(0.17f, 0.222f, 0.66f, 0.075f, cleared ? result : "敗北");
            RunLabel(0.17f, 0.315f, 0.66f, 0.065f, message);
            if (cleared)
            {
                var stats = "撃破 " + guardsDefeated.ToString() +
                    "  /  報酬 " + chapterReward.ToString() + " 金貨" +
                    "  /  レベル " + Level().ToString();
                RunLabel(0.17f, 0.39f, 0.66f, 0.065f, stats);
            }
            if (cleared && CanSaveCheckpoint() && !checkpointSaved)
            {
                OfferRunAction(0.17f, 0.50f, 0.30f, 0.073f, "保存を再試行", RunAction.SaveProgress);
            }
            if (canRestartExhibition)
            {
                OfferRunAction(0.53f, 0.50f, 0.30f, 0.073f, "次の方 [F9]", RunAction.ExhibitionRestart);
            }
            else if (CanReturnToTitle())
            {
                OfferRunAction(0.53f, 0.50f, 0.30f, 0.073f, "タイトル [Esc]", RunAction.ReturnToTitle);
            }
            if (!cleared)
            {
                OfferRunAction(0.17f, 0.50f, 0.30f, 0.073f, "再挑戦 [R]", RunAction.Retry);
            }
            if (cleared && checkpointSaved)
            {
                if (nextScene.Id == "")
                {
                    OfferRunAction(0.17f, 0.50f, 0.33f, 0.073f, "エンディング [Enter]", RunAction.Credits);
                }
                else
                {
                    OfferRunAction(0.17f, 0.50f, 0.33f, 0.073f, "次の保管庫 [Enter]", RunAction.NextDungeon);
                }
            }
            return selectedAction;
        }

        return DrawStatus(message, GetGuide());
    }

    private RunAction DrawStatus(string message, OpeningGuide openingGuide)
    {
        Label(0.03f, 0.03f, 0.28f, 0.06f, "体力 " + hp.ToString() + "/" + MaxHp().ToString());
        Bar(0.03f, 0.095f, 0.28f, 0.022f, MathF.Min(1f, MathF.Max(0f, hp * 1f / MaxHp())));
        RunLabel(0.34f, 0.03f, 0.32f, 0.06f, (isScout ? "斥候" : "剣士") + " レベル " + Level().ToString());
        Label(0.69f, 0.03f, 0.28f, 0.06f, "所持金 " + gold.ToString() + " 金貨");

        OfferRunAction(0.03f, 0.131f, 0.21f, 0.062f, "所持品 [I]", RunAction.Inventory);
        if (phase == RunPhase.Base)
        {
            OfferRunAction(0.27f, 0.131f, 0.20f, 0.062f, "店 [E]", RunAction.Shop);
            OfferRunAction(0.50f, 0.131f, 0.20f, 0.062f, "会話 [F]", RunAction.Talk);
        }
        OfferRunAction(0.73f, 0.131f, 0.24f, 0.062f, "ポーズ [Esc]", RunAction.Pause);
        if (panel == RunPanel.None)
        {
            // 戦闘中は画面中央の番人と通路を隠さないよう、操作と進行を両側に置く
            Label(0.03f, 0.207f, 0.30f, 0.062f, "移動 [WASD]");
            Label(0.03f, 0.279f, 0.30f, 0.062f, "攻撃 [左クリック]");
            Label(0.03f, 0.351f, 0.32f, 0.062f, isGuarding ? "防御中" : "防御 [右ボタン長押し]");
            Label(0.03f, 0.423f, 0.32f, 0.062f, powerCooldown == 0f ? "強攻撃 [中クリック]" : "強攻撃 回復中");
            RunLabel(0.03f, 0.495f, 0.30f, 0.062f, potionName + " ×" + potions.ToString() + " [H]");
            var guardsRemaining = Math.Max(0, guardsRequired - guardsDefeated);
            var goal = "歯車を回収する";
            var detail = message;
            if (hasSalvage)
            {
                goal = "拠点に帰る";
            }
            else if (openingGuide == OpeningGuide.BuySword)
            {
                goal = phase == RunPhase.Base ? "1/3 店を開く [E]" : "1/3 拠点に戻る";
                detail = "短剣を購入する";
            }
            else if (openingGuide == OpeningGuide.EquipSword)
            {
                goal = "2/3 所持品 [I]";
                detail = "短剣を装備する";
            }
            else if (openingGuide == OpeningGuide.Explore)
            {
                goal = "3/3 探索へ [W]";
                detail = "北の入口から出発";
            }
            else if (requiresKey && !isGateOpen)
            {
                goal = hasKey ? "封印扉を開く" : "保管庫の鍵を探す";
            }
            else if (guardsRemaining > 0)
            {
                goal = "残りの番人 " + guardsRemaining.ToString();
            }
            RunLabel(0.67f, 0.207f, 0.30f, 0.062f, nameJa);
            RunLabel(0.67f, 0.279f, 0.30f, 0.062f, goal);
            if (detail != "")
            {
                RunLabel(0.67f, 0.351f, 0.30f, 0.066f, detail);
            }
            return selectedAction;
        }

        return DrawBasePanel(message, openingGuide);
    }

    private RunAction DrawBasePanel(string message, OpeningGuide openingGuide)
    {
        OfferRunAction(0.74f, 0.284f, 0.17f, 0.064f, "閉じる [Esc]", RunAction.Close);
        switch (panel)
        {
        case RunPanel.None:
            break;
        case RunPanel.Inventory:
            Label(0.09f, 0.284f, 0.64f, 0.064f, "所持品");
            if (ownsSword)
            {
                RunLabel(0.09f, 0.355f, 0.57f, 0.064f, swordName);
                if (swordEquipped)
                {
                    Label(0.67f, 0.355f, 0.24f, 0.064f, "装備中");
                }
                else
                {
                    var equip = openingGuide == OpeningGuide.EquipSword
                        ? "装備 [Enter]" : "装備する";
                    OfferRunAction(0.67f, 0.355f, 0.24f, 0.064f, equip, RunAction.EquipSword);
                }
            }
            else
            {
                Label(0.09f, 0.355f, 0.82f, 0.064f, "武器なし");
            }
            RunLabel(0.09f, 0.426f, 0.57f, 0.064f, potionName + " ×" + potions.ToString());
            if (potions > 0 && hp < MaxHp())
            {
                OfferRunAction(0.67f, 0.426f, 0.24f, 0.064f, "使う [H]", RunAction.UsePotion);
            }
            if (hasSalvage)
            {
                RunLabel(0.09f, 0.497f, 0.82f, 0.064f, salvageName + " ×1");
            }
            Label(0.09f, 0.568f, 0.82f, 0.064f, "攻撃力 " + Attack().ToString() +
                  "  /  経験値 " + experience.ToString());
            break;
        case RunPanel.Shop:
            Label(0.09f, 0.284f, 0.64f, 0.064f, "拠点の店");
            RunLabel(0.09f, 0.355f, 0.57f, 0.064f, swordName);
            if (ownsSword)
            {
                Label(0.67f, 0.355f, 0.24f, 0.064f, "購入済み");
            }
            else
            {
                var buy = "購入 " + swordPrice.ToString() + " 金貨";
                if (openingGuide == OpeningGuide.BuySword)
                {
                    buy += " [Enter]";
                }
                OfferRunAction(0.67f, 0.355f, 0.24f, 0.064f, buy, RunAction.BuySword);
            }
            RunLabel(0.09f, 0.426f, 0.57f, 0.064f, potionName);
            OfferRunAction(0.67f, 0.426f, 0.24f, 0.064f, "購入 " + potionPrice.ToString() + " 金貨", RunAction.BuyPotion);
            break;
        case RunPanel.Settings:
        case RunPanel.Pause:
        case RunPanel.PauseSettings:
        case RunPanel.ConfirmTitle:
        case RunPanel.Credits:
            break;
        case RunPanel.Talk:
            Label(0.09f, 0.284f, 0.64f, 0.064f, "拠点の番人");
            Label(0.09f, 0.355f, 0.82f, 0.064f, "遺跡の歯車を見つけて、ここへ持ち帰ってくれ。");
            Label(0.09f, 0.426f, 0.82f, 0.064f, "出かける前に剣を装備し、回復薬も持っていくといい。");
            break;
        }

        if (panel == RunPanel.Inventory && openingGuide == OpeningGuide.Explore)
        {
            Label(0.09f, 0.645f, 0.82f, 0.066f, "閉じて [Esc] 北の入口へ [W]");
        }
        else if (panel == RunPanel.Shop && openingGuide == OpeningGuide.EquipSword)
        {
            Label(0.09f, 0.572f, 0.82f, 0.066f, "所持品 [I] を開いて短剣を装備");
        }
        else if (message != "")
        {
            var y = panel == RunPanel.Inventory ? 0.645f : 0.572f;
            RunLabel(0.03f, y, 0.94f, 0.066f, message);
        }
        return selectedAction;
    }

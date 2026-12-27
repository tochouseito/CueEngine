private enum RunPhase { Briefing, Base, Exploring, Cleared, Defeated }
    private enum RunPanel { None, Inventory, Shop, Settings, Talk, Pause, PauseSettings, ConfirmTitle, Credits }
    private enum OpeningGuide { None, BuySword, EquipSword, Explore }
    private enum RunAction
    {
        None, Inventory, Shop, Settings, Talk, Close, BuySword, BuyPotion, EquipSword, UsePotion,
        LowerMaster, RaiseMaster, LowerBgm, RaiseBgm, LowerSfx, RaiseSfx, Retry, SaveProgress,
        Begin, ChooseScout, Pause, OpenPauseSettings, BackToPause, ConfirmTitle, Resume, NextDungeon,
        Credits, ReturnToTitle, ExhibitionRestart
    }

    private SceneRequest transition;
    private bool transitioning;
    private bool transitionFailed;
    private int masterVolume = 100;
    private int bgmVolume = 70;
    private int sfxVolume = 100;
    private bool preferenceSaveFailed;

    private void SwitchScene(SceneRef target)
    {
        if (transitioning) return;
        transition = LoadScene(target);
        transitionFailed = false;
        transitioning = true;
    }

    private bool IsSceneTransitioning() => transitioning;
    private bool DidSceneTransitionFail() => transitionFailed;

    private bool DrawSceneTransition()
    {
        if (!transitioning) return false;
        var state = SceneStatus(transition);
        if (state == SceneLoadState.Loading)
        {
            Label(0.3f, 0.44f, 0.4f, 0.1f, "読み込み中…");
            return true;
        }
        transitioning = false;
        if (state == SceneLoadState.Ready)
        {
            // 遷移先の公開まで古いシーンを残す。確定前に入力を二度消費しない
            UnloadCurrentScene();
            return true;
        }
        transitionFailed = true;
        return false;
    }

    private void ApplyMixer()
    {
        SetMasterVolume(masterVolume / 100f);
        SetBgmVolume(bgmVolume / 100f);
        SetSfxVolume(sfxVolume / 100f);
    }

    private void LoadPreferences()
    {
        exhibition = LaunchFlag("DUNGEON_EXHIBITION");
        if (HasSave(VolumeSlot()))
        {
            var text = LoadText(VolumeSlot());
            int master = TextRecord.Number(text, 0, -1);
            int music = TextRecord.Number(text, 1, -1);
            int effects = TextRecord.Number(text, 2, -1);
            if (TextRecord.Count(text) == 3 && master >= 0 && master <= 100 &&
                music >= 0 && music <= 100 && effects >= 0 && effects <= 100)
            {
                masterVolume = master;
                bgmVolume = music;
                sfxVolume = effects;
            }
        }
        ApplyMixer();
    }

    private bool ApplyPreference(RunAction action)
    {
        switch (action)
        {
            case RunAction.LowerMaster:
            case RunAction.RaiseMaster:
                masterVolume = System.Math.Clamp(masterVolume + (action == RunAction.LowerMaster ? -10 : 10), 0, 100);
                break;
            case RunAction.LowerBgm:
            case RunAction.RaiseBgm:
                bgmVolume = System.Math.Clamp(bgmVolume + (action == RunAction.LowerBgm ? -10 : 10), 0, 100);
                break;
            case RunAction.LowerSfx:
            case RunAction.RaiseSfx:
                sfxVolume = System.Math.Clamp(sfxVolume + (action == RunAction.LowerSfx ? -10 : 10), 0, 100);
                break;
            default:
                return false;
        }
        ApplyMixer();
        preferenceSaveFailed = !SaveText(VolumeSlot(), masterVolume.ToString() + " " +
            bgmVolume.ToString() + " " + sfxVolume.ToString() + "\n");
        return true;
    }

    private RunAction VolumeRow(float y, string name, int level, RunAction lower, RunAction raise, RunAction previous)
    {
        Label(0.14f, y, 0.49f, 0.064f, name + " " + level.ToString() + "%");
        var action = previous;
        if (level > 0 && Button(0.66f, y, 0.09f, 0.064f, "-")) action = lower;
        if (level < 100 && Button(0.77f, y, 0.09f, 0.064f, "+")) action = raise;
        return action;
    }

    private RunAction DrawOptions(RunAction back)
    {
        Label(0.14f, 0.125f, 0.72f, 0.072f, "音量設定");
        var result = VolumeRow(0.21f, "全体", masterVolume, RunAction.LowerMaster, RunAction.RaiseMaster, RunAction.None);
        result = VolumeRow(0.285f, "音楽", bgmVolume, RunAction.LowerBgm, RunAction.RaiseBgm, result);
        result = VolumeRow(0.36f, "効果音", sfxVolume, RunAction.LowerSfx, RunAction.RaiseSfx, result);
        if (Button(0.14f, 0.445f, 0.27f, 0.072f, "戻る [Esc]")) result = back;
        if (preferenceSaveFailed) Label(0.14f, 0.525f, 0.72f, 0.062f, "音量設定を保存できませんでした。");
        return result;
    }

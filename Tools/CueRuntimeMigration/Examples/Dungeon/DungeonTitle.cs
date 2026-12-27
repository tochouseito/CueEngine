using Cue;

[Script("game.DungeonTitle", "Dungeon Title", 1)]
[NativeBase("Native/DungeonTitle.h", "game::DungeonTitle")]
public sealed class DungeonTitle : Behaviour
{
    [Property("firstDungeon", "First dungeon")] private SceneRef firstDungeon;
    [Property("secondDungeon", "Legacy save after Bronze Vault")] private SceneRef legacySecond;
    [Property("legacyThird", "Legacy save after Lower Vault")] private SceneRef legacyThird;

    private bool settingsOpen;
    private bool confirmNew;

    protected override void Start()
    {
        LoadPreferences();
        if (!IsExhibition())
        {
            // 展示モードでは前の参加者の進行を引き継がない
            ReadCheckpoint(legacySecond, legacyThird);
        }
        Report(0, "DungeonTitle.started");
    }

    protected override void Update()
    {
        if (DrawSceneTransition())
        {
            return;
        }
        if (IsExhibition() && Input.ButtonPressed("ExhibitionRestart"))
        {
            StartNewGame();
            return;
        }
        if (settingsOpen)
        {
            var close = DrawSettings();
            if (close || Input.ButtonPressed("ReturnToTitle") || Input.ButtonPressed("Settings"))
            {
                settingsOpen = false;
            }
            else
            {
                ApplySettings();
            }
            return;
        }
        if (confirmNew)
        {
            ConfirmNewGame();
            return;
        }

        // ボタンと入力アクションの両方で、同じ順序で遷移を判定する
        Label(0.28f, 0.16f, 0.44f, 0.12f, "ダンジョン");
        var newGame = Button(0.28f, 0.33f, 0.44f, 0.084f, "新しく始める [Enter]");
        var resume = false;
        if (IsExhibition())
        {
            Label(0.28f, 0.432f, 0.44f, 0.084f, "展示モード / 交代 [F9]");
        }
        else if (CanContinue())
        {
            resume = Button(0.28f, 0.432f, 0.44f, 0.084f, "続きから [C]");
        }
        else
        {
            Label(0.28f, 0.432f, 0.44f, 0.084f, CheckpointMessage());
        }
        var options = Button(0.28f, 0.534f, 0.44f, 0.084f, "設定 [Tab]");
        if (HasCheckpoint())
        {
            Label(0.28f, 0.64f, 0.44f, 0.065f, ProgressSummary());
        }
        if (DidSceneTransitionFail())
        {
            Label(0.23f, 0.74f, 0.54f, 0.072f, "読み込めませんでした。再試行してください。");
        }

        if (newGame || Input.ButtonPressed("NewCampaign"))
        {
            if (HasCheckpoint())
            {
                confirmNew = true;
            }
            else
            {
                StartNewGame();
            }
        }
        else if (CanContinue() && (resume || Input.ButtonPressed("ContinueCampaign")))
        {
            SwitchScene(ContinueScene());
        }
        else if (options || Input.ButtonPressed("Settings"))
        {
            settingsOpen = true;
        }
    }

    private void ConfirmNewGame()
    {
        Label(0.19f, 0.27f, 0.62f, 0.084f, "新しく始めますか？");
        Label(0.19f, 0.37f, 0.62f, 0.074f, "新しく踏破するまでは現在のセーブが残ります。");
        var back = Button(0.19f, 0.48f, 0.29f, 0.074f, "戻る [Esc]");
        var begin = Button(0.52f, 0.48f, 0.29f, 0.074f, "開始 [Enter]");
        if (back || Input.ButtonPressed("ReturnToTitle"))
        {
            confirmNew = false;
        }
        else if (begin || Input.ButtonPressed("NewCampaign"))
        {
            confirmNew = false;
            StartNewGame();
        }
    }

    private void StartNewGame()
    {
        SwitchScene(firstDungeon);
        if (IsExhibition())
        {
            Report(0, "DungeonTitle.exhibition_start");
        }
    }

    [NativeCall("load_preferences")] private extern void LoadPreferences();
    [NativeCall("is_exhibition")] private extern bool IsExhibition();
    [NativeCall("read_checkpoint")] private extern void ReadCheckpoint(SceneRef second, SceneRef third);
    [NativeCall("draw_scene_transition")] private extern bool DrawSceneTransition();
    [NativeCall("draw_settings")] private extern bool DrawSettings();
    [NativeCall("apply_settings")] private extern void ApplySettings();
    [NativeCall("can_continue")] private extern bool CanContinue();
    [NativeCall("checkpoint_message")] private extern string CheckpointMessage();
    [NativeCall("has_checkpoint")] private extern bool HasCheckpoint();
    [NativeCall("progress_summary")] private extern string ProgressSummary();
    [NativeCall("did_scene_transition_fail")] private extern bool DidSceneTransitionFail();
    [NativeCall("switch_scene")] private extern void SwitchScene(SceneRef target);
    [NativeCall("continue_scene")] private extern SceneRef ContinueScene();
}

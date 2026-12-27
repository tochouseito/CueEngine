using Cue;

[Script("game.DungeonTitle", "Dungeon Title", 1)]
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
            ReadCheckpoint();
            if (cpReady)
            {
                // 旧セーブは章数から参照を復元し、新形式は保存された ID で再開する
                continueScene = cpLegacy ? (cpCleared == 1 ? legacySecond : legacyThird) : SceneById(cpNextScene);
            }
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
            var action = DrawOptions(RunAction.Close);
            if (action == RunAction.Close || Input.ButtonPressed("ReturnToTitle") || Input.ButtonPressed("Settings"))
            {
                settingsOpen = false;
            }
            else
            {
                ApplyPreference(action);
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
        if (cpReady)
        {
            Label(0.28f, 0.64f, 0.44f, 0.065f, ProgressSummary());
        }
        if (DidSceneTransitionFail())
        {
            Label(0.23f, 0.74f, 0.54f, 0.072f, "読み込めませんでした。再試行してください。");
        }

        if (newGame || Input.ButtonPressed("NewCampaign"))
        {
            if (cpReady)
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
            SwitchScene(continueScene);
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

    private SceneRef continueScene;

    private bool CanContinue() => continueScene.Id != "";

    private string ProgressSummary()
    {
        return "踏破数 " + cpCleared.ToString() + "  /  所持金 " + cpGold.ToString() + " 金貨";
    }

    private string CheckpointMessage()
    {
        if (cpReady)
        {
            return "キャンペーン踏破済み";
        }
        return cpInvalid ? "セーブデータを読み込めません" : "セーブデータがありません";
    }

    // cue-include Storage.cs.inc
    // cue-include Options.cs.inc
}

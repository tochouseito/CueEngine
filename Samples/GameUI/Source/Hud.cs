using Cue;

[Script("sample.Hud", "Game UI", 1)]
public sealed class Hud : Behaviour
{
    // Inspector で配置した要素を参照する。名前や並び順を変えても参照を保持できる
    [Property("apply", "Equip button")]
    private ObjectRef apply;
    [Property("label", "Status label")]
    private ObjectRef label;
    [Property("slider", "Power slider")]
    private ObjectRef slider;
    [Property("bar", "Power bar")]
    private ObjectRef bar;
    private bool equipped = false;

    protected override void Start()
    {
        TrySetMainCamera("Camera");
        // 初回起動時はプロジェクトの入力設定で開始する
        if (!Input.LoadBindings(1u))
        {
            Report(1u, "Input profile unavailable");
        }
    }

    protected override void Update()
    {
        // 装飾はボタンやスライダーの操作を遮らない。色の最後の成分は不透明度
        var cyan = new UIColor(0.15f, 0.9f, 1.0f);
        var panel = new UIColor(0.02f, 0.08f, 0.13f, 0.8f);
        var style = new UIStyle(panel, new UIColor(1, 1, 1), cyan, cyan, 1, 5, 8, 1);
        UiRect(0.04f, 0.84f, 0.36f, 0.12f, panel);
        UiRectOutline(0.04f, 0.84f, 0.36f, 0.12f, cyan, 2, 1u);
        UiDrawLine(new Float2(0.06f, 0.9f), new Float2(0.09f, 0.9f), cyan, 2, 2u);
        // プレイヤー別のキー変更を保存する。R で既定の E に戻す
        if (Input.WasPressed(GameKey.B))
        {
            if (!Input.Rebind("Equip", 0u, GameKey.J) || !Input.SaveBindings(1u))
            {
                Report(1u, "Cannot save rebind");
            }
        }
        if (Input.WasPressed(GameKey.R) && !Input.ResetBindings(1u))
        {
            Report(1u, "Cannot reset rebind");
        }
        if (Exists(apply) && Exists(label) && (UiPressed(apply) || Input.ButtonPressed("Equip")))
        {
            equipped = !equipped;
            SetUiText(label, equipped ? "剣を装備中" : "装備なし");
        }
        // 操作した Tick から、既存の表示と同じ装備状態を表示する
        Label(0.1f, 0.86f, 0.28f, 0.08f, equipped ? "装備中" : "未装備", style);
        if (Exists(slider) && Exists(bar))
        {
            SetUiValue(bar, UiValue(slider));
            // 背景をクリックすると押した X 座標でゲージを変更。UI が受け取ったクリックは届かない
            if (Input.HasPointerPress())
            {
                var point = Input.PointerPress();
                SetUiValue(slider, point.X);
            }
        }
    }
}

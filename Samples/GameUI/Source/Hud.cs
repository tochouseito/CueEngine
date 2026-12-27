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

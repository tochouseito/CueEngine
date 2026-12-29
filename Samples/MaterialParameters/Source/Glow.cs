using Cue;

[Script("sample.Glow", "Material parameters", 1)]
public sealed class Glow : Behaviour
{
    private float elapsed = 0.0f;
    private float flash = 0.0f;

    protected override void Start()
    {
        TrySetMainCamera("Camera");
    }

    protected override void Update()
    {
        // 右の板と同じ材質を使い、左の板だけ UV の横方向へ 2 秒で発光マスクを進める
        var target = Self();
        elapsed += DeltaTime;
        if (elapsed < 2.0f)
        {
            SetMaterialFloat(target, 0, "SweepPosition", elapsed * 0.5f);
            SetMaterialColor(target, 0, "GlowColor", new Float3(0.0f, 0.9f, 1.0f), 1.0f);
        }
        else
        {
            // 1 秒間は保存値を表示する。複数回解除しても結果は変わらない
            ClearMaterialParameter(target, 0, "SweepPosition");
            ClearMaterialParameter(target, 0, "GlowColor");
            if (elapsed >= 3.0f)
            {
                elapsed = 0.0f;
            }
        }

        // Space で強度を一時的に上書きし、解除時は材質に保存した 0.8 へ戻す
        if (Input.WasPressed(GameKey.Space))
        {
            flash = 0.25f;
        }
        if (flash > 0.0f)
        {
            SetMaterialFloat(target, 0, "GlowIntensity", 3.0f);
            flash -= DeltaTime;
            if (flash <= 0.0f)
            {
                ClearMaterialParameter(target, 0, "GlowIntensity");
            }
        }
    }
}

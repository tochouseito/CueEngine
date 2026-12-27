using Cue;

[Script("sample.Gate", "Gate", 1)]
public sealed class Gate : Behaviour
{
    private float elapsed;
    private bool opened;

    protected override void Update()
    {
        elapsed += DeltaTime;
        if (!opened && elapsed >= 1f)
        {
            // Collider ごと通路の外へ退避し、変更したタイルだけを再計算させる
            Transform.Position.Z = 8f;
            Report(0, "NavigationLinks.open");
            opened = true;
        }
    }
}

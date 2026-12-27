using Cue;

[Script("test.EffectProbe", "Effect Probe", 1)]
public sealed class EffectProbe : Behaviour
{
    [Property("burst", "After effect")]
    private EffectRef burst;

    protected override void Update()
    {
        // Inspector で割り当てた .cuefx の準備中は現在の再生を維持する
        if (Input.WasPressed(GameKey.B))
        {
            ReplaceEffect(burst);
        }
        if (Input.WasPressed(GameKey.X))
        {
            CancelEffectChange();
        }
    }

    protected override void OnEffectEvent(EffectEvent reason)
    {
        if (reason == EffectEvent.Completed)
        {
            Report(0, "Burst completed");
        }
        if (reason == EffectEvent.Failed)
        {
            Report(1, "Effect load failed");
        }
    }
}

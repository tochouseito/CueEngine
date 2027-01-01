using Cue;

[Script("probe.Wave", "Wave", 1)]
[NativeBase("Native/Load.h", "probe::WaveBase")]
public sealed class Wave : Behaviour
{
    [Property("pod", "Prefab")] private PrefabRef pod;
    [NativeCall("advance_wave")] private extern void Step(PrefabRef asset);
    protected override void Update() { Step(pod); }
}

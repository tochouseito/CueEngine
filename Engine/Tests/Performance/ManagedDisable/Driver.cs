using Cue;
[Script("probe.Driver", "Driver", 1)]
[NativeBase("Native/Probe.h", "probe::Control")]
public sealed class Driver : Behaviour
{
    [NativeCall("drive")] private extern void Drive();
    protected override void Start() { SetMainCamera(); }
    protected override void Update() { Drive(); }
}

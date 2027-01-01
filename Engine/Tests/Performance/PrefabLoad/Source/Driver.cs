using Cue;

[Script("probe.Driver", "Driver", 1)]
[NativeBase("Native/Load.h", "probe::DriverBase")]
public sealed class Driver : Behaviour
{
    [Property("room", "Scene")] private SceneRef room;
    [NativeCall("drive")] private extern void Step(SceneRef asset);
    protected override void Start() { SetMainCamera(); }
    protected override void Update() { Step(room); }
}

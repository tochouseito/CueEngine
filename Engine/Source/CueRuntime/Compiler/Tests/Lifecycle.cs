using Cue;

[Script("test.Lifecycle", "Lifecycle", 1)]
public sealed class Lifecycle : Behaviour
{
    private int step = 0;
    protected override void Awake() { step = 1; }
    protected override void Start() { step += 1; }
    protected override void OnEnable() { step += 1; }
    protected override void FixedUpdate() { step += 1; }
    protected override void LateUpdate() { step += 1; }
    protected override void OnTriggerEnter(Collision hit) { if (hit.IsTrigger) step += 1; }
    protected override void OnTriggerStay(Collision hit) { if (hit.IsTrigger) step += 1; }
    protected override void OnTriggerExit(Collision hit) { if (hit.IsTrigger) step += 1; }
    protected override void OnApplicationFocus(bool focused) { if (focused) step += 1; }
    protected override void OnApplicationPause(bool paused) { if (paused) step += 1; }
    protected override void OnDisable() { step += 1; }
    protected override void OnDestroy() { step = 0; }
}

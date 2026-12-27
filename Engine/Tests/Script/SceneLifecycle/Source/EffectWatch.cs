using Cue;

[Script("check.EffectWatch", "Effect watch", 1)]
public sealed class EffectWatch : Behaviour
{
    [Property("burst", "Burst")]
    private EffectRef burst;
    [Property("isRoom", "Is room")]
    private bool isRoom;
    private float elapsed;

    protected override void Start()
    {
        if (isRoom)
        {
            SetMainCamera("RoomCamera");
        }
        Report(0, isRoom ? "M26 Room entered" : "M26 Prefab entered");
        ReplaceEffect(burst);
        CancelEffectChange();
        ReplaceEffect(burst);
    }

    protected override void Update()
    {
        elapsed += DeltaTime;
        if (isRoom && elapsed > 4.0f)
        {
            Report(0, "M26 Unload final Room");
            UnloadCurrentScene();
        }
    }

    protected override void OnEffectEvent(EffectEvent reason)
    {
        if (reason == EffectEvent.Cancelled)
        {
            Report(0, "M26 Effect Cancelled");
        }
        if (reason == EffectEvent.Replaced)
        {
            Report(0, "M26 Effect Replaced");
        }
        if (reason == EffectEvent.Completed)
        {
            Report(0, "M26 Effect Completed");
            // 破棄時に別の終了理由を一度だけ受け取るため、再開後の再生時間は進めない
            PlayEffect();
            PauseEffect();
        }
        if (reason == EffectEvent.SceneDestroyed)
        {
            Report(0, "M26 Effect SceneDestroyed");
        }
        if (reason == EffectEvent.Failed)
        {
            Report(2, "M26 Effect Failed");
        }
    }

    protected override void OnDisable()
    {
        Report(0, isRoom ? "M26 Room exited" : "M26 Prefab exited");
    }
}

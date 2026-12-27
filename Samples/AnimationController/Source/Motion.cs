using Cue;

[Script("sample.Motion", "Motion", 1)]
public sealed class MotionBehaviour : Behaviour
{
    private float seconds = 0f;
    private bool requested = false;

    protected override void Start()
    {
        SetMainCamera("Camera");
    }

    protected override void Update()
    {
        // 同じ定義を持つ下段には入力を渡さず、上段だけ方向と速さを段階的に切り替える
        seconds += DeltaTime;
        if (seconds >= 5f)
        {
            seconds -= 5f;
            requested = false;
        }
        bool moving = seconds >= 0.5f && seconds < 3f;
        SetAnimationInt("Mode", moving ? 1 : 0);
        SetAnimationBool("Ready", moving);
        SetAnimationFloat("Direction", seconds >= 2.2f ? 1f : 0f);
        SetAnimationFloat("Speed", seconds >= 1.4f && seconds < 2.2f ? 1f : 0.4f);

        // 一度だけ要求し、動作の完了と待機への復帰は Controller の Exit Time に任せる
        if (seconds >= 3f && !requested)
        {
            SetAnimationTrigger("Gesture");
            requested = true;
        }
    }
}

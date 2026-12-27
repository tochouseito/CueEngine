using Cue;

[Script("sample.Locomotion", "Locomotion", 1)]
public sealed class LocomotionBehaviour : Behaviour
{
    private float seconds = 0f;

    protected override void Start()
    {
        SetMainCamera("Camera");
    }

    protected override void Update()
    {
        // 速度を往復させる。状態の切り替えと中間の姿勢は Scene の設定に従う
        seconds += DeltaTime;
        if (seconds >= 10f)
        {
            seconds -= 10f;
        }
        float speed = seconds < 5f ? seconds : 10f - seconds;
        SetAnimationSpeed(speed < 1f ? 0f : speed - 1f);
    }
}

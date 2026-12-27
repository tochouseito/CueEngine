using Cue;

[NativeBase("Native/CheckAuthoring.h", "validation::CheckAuthoring")]
[Script("sample.RotateCube", "Rotate Cube", 1)]
public sealed class RotateCubeBehaviour : Behaviour
{
    [Property("speed", "Speed (degrees/sec)", -36000, 36000)]
    private float speed = 90f;
    [Property("isRotating", "Rotate")]
    private bool rotating = true;

    [NativeCall("check")]
    private extern void Check();

    protected override void Start()
    {
        Check();
    }

    protected override void Update()
    {
        if (rotating)
        {
            Transform.Rotate.Y += speed * DeltaTime;
        }
    }
}

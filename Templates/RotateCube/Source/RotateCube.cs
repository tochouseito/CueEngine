using Cue;

[Script("sample.RotateCube", "Rotate Cube", 1)]
public sealed class RotateCubeBehaviour : Behaviour
{
    [Property("speed", "Speed (degrees/sec)", -36000, 36000)]
    private float speed = 90f;
    [Property("isRotating", "Rotate")]
    private bool rotating = true;

    protected override void Start()
    {
        SetMainCamera("Camera");
    }

    protected override void Update()
    {
        if (rotating)
        {
            Transform.Rotate.Y += speed * DeltaTime;
        }
    }
}

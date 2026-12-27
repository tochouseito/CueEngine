using Cue;

[Script("sample.RotateCube", "Rotate Cube", 2)]
public sealed class RotateCubeBehaviour : Behaviour
{
    [Property("speed", "Rotation speed (degrees/sec)", -36000, 36000)]
    private float speed = 90f;
    [Property("isRotating", "Rotate")]
    private bool rotating = true;
    [Property("reverse", "Reverse")]
    private bool reverse = false;

    private Float3 spawn;

    protected override void Start()
    {
        TrySetMainCamera("Camera");
        spawn = Transform.Position;
    }

    protected override void Update()
    {
        if (Input.WasPressed(GameKey.Space))
        {
            Transform.Position = spawn;
        }
        else
        {
            var x = (Input.IsDown(GameKey.D) ? 1f : 0f) - (Input.IsDown(GameKey.A) ? 1f : 0f);
            var y = (Input.IsDown(GameKey.W) ? 1f : 0f) - (Input.IsDown(GameKey.S) ? 1f : 0f);
            if (x != 0 || y != 0)
            {
                var scale = x != 0 && y != 0 ? 0.70710678f : 1f;
                var step = 1.5f * scale * DeltaTime;
                Transform.Translate(x * step, y * step);
            }
        }
        if (rotating)
        {
            Transform.Rotate.Y += (reverse ? -speed : speed) * DeltaTime;
        }
    }
}

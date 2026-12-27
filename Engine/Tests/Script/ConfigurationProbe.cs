using Cue;

[NativeBase("Native/ConfigurationProbe.h", "validation::ConfigurationProbe")]
[Script("test.Failure", "Failure Fixture", 1)]
public sealed class ConfigurationProbe : Behaviour
{
    [Property("mode", "Mode")]
    private float mode = 0f;

    [NativeCall("raise_failure")]
    private extern void RaiseFailure(float value);

    protected override void Start()
    {
        SetMainCamera("Camera");
        if (mode == 9)
        {
            RaiseFailure(mode);
        }
    }

    protected override void Update()
    {
        if (mode == 6)
        {
            Transform.Rotate.Y += 60f * DeltaTime;
        }
        else
        {
            RaiseFailure(mode);
        }
    }
}

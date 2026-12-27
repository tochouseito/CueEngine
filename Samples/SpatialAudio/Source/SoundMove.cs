using Cue;

[Script("sample.SoundMove", "3D emitter", 1)]
public sealed class SoundMove : Behaviour
{
    // Inspector で変更できる移動速度と個別音量
    [Property("speed", "Movement (m/s)", 0.0, 10.0)]
    private float speed = 3.0f;
    [Property("volume", "Emitter volume", 0.0, 1.0)]
    private float volume = 0.7f;

    protected override void Start()
    {
        SetMainCamera("Camera");
        SetAudioSourceVolume(volume);
    }

    protected override void Update()
    {
        float step = speed * DeltaTime;
        if (Input.IsDown(GameKey.A))
        {
            Transform.Translate(-step, 0f, 0f);
        }
        if (Input.IsDown(GameKey.D))
        {
            Transform.Translate(step, 0f, 0f);
        }
        if (Input.IsDown(GameKey.W))
        {
            Transform.Translate(0f, 0f, -step);
        }
        if (Input.IsDown(GameKey.S))
        {
            Transform.Translate(0f, 0f, step);
        }
        if (Input.WasPressed(GameKey.X))
        {
            StopAudioSource();
        }
        if (Input.WasPressed(GameKey.R))
        {
            PlayAudioSource();
        }
        if (Input.WasPressed(GameKey.B))
        {
            SetBgmVolume(0f);
        }
        if (Input.WasPressed(GameKey.F))
        {
            SetSfxVolume(0f);
        }
        if (Input.WasPressed(GameKey.M))
        {
            SetMasterVolume(0f);
        }
        if (Input.WasPressed(GameKey.Space))
        {
            SetMasterVolume(1f);
            SetBgmVolume(1f);
            SetSfxVolume(1f);
        }
    }
}

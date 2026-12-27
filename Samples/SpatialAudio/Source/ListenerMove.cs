using Cue;

[Script("sample.ListenerMove", "3D listener", 1)]
public sealed class ListenerMove : Behaviour
{
    protected override void Update()
    {
        // リスナーの操作はカメラとは独立して行う
        float step = 3.0f * DeltaTime;
        if (Input.IsDown(GameKey.Left))
        {
            Transform.Translate(-step, 0f, 0f);
        }
        if (Input.IsDown(GameKey.Right))
        {
            Transform.Translate(step, 0f, 0f);
        }
        if (Input.IsDown(GameKey.Up))
        {
            Transform.Translate(0f, 0f, -step);
        }
        if (Input.IsDown(GameKey.Down))
        {
            Transform.Translate(0f, 0f, step);
        }
        if (Input.WasPressed(GameKey.Q))
        {
            Transform.Rotate.Y += 180f;
        }
    }
}

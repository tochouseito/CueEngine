using System;
using Cue;

[Script("game.PlayerMovement", "Player Movement", 1)]
public sealed class PlayerMovement : Behaviour
{
    protected override void Update()
    {
        var move = Input.Vector("Move");
        if (move.X == 0f && move.Y == 0f)
        {
            return;
        }

        // アナログ入力の強さを残し、斜め入力の速度は毎秒 3 m を上限にする
        var length = MathF.Sqrt(move.X * move.X + move.Y * move.Y);
        var distance = 3f * DeltaTime / MathF.Max(1f, length);
        Transform.Translate(move.X * distance, 0f, -move.Y * distance);
    }

    protected override void OnCollisionEnter(Collision collision)
    {
        if (!collision.IsTrigger)
        {
            Report(0, "Player contacted a solid collider");
        }
    }
}

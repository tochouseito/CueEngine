using Cue;

[Script("test.AnimationInputs", "Animation inputs", 1)]
public sealed class AnimationInputs : Behaviour
{
    protected override void Update()
    {
        // Controller の Float、Int、Bool の宣言と同じ名前で設定する
        SetAnimationFloat("Forward", Input.IsDown(GameKey.W) ? 1.0f : 0.0f);
        SetAnimationInt("Weapon", 2);
        SetAnimationBool("Running", Input.IsDown(GameKey.LeftShift));

        // まだ遷移に使われていない要求だけを取り下げられる
        if (Input.WasPressed(GameKey.Space))
        {
            SetAnimationTrigger("Jump");
        }
        if (Input.WasPressed(GameKey.Escape))
        {
            ResetAnimationTrigger("Jump");
        }
    }
}

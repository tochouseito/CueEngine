using Cue;

[NativeBase("Native/LocomotionTestProbe.h", "validation::LocomotionTestProbe")]
[Script("test.Locomotion", "Locomotion Validation", 1)]
public sealed class LocomotionTest : Behaviour
{
    // 観測ログやフレーム境界の検査にはテスト専用のネイティブ処理を使う
    [NativeCall("observe")]
    private extern float Observe();

    protected override void Update()
    {
        // 速度から状態と重みを決めるのは Scene のグラフに任せる
        SetAnimationSpeed(Observe());
    }
}

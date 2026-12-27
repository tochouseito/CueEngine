using Cue;

[NativeBase("Native/DirectionalLightsCameraProbe.h", "validation::DirectionalLightsCameraProbe")]
[Script("game.DirectionalLightsCamera", "Directional Lights Camera", 1)]
public sealed class DirectionalLightsCamera : Behaviour
{
    // 観測ログやフレーム境界の検査にはテスト専用のネイティブ処理を使う
    [NativeCall("observe")]
    private extern void Observe();

    protected override void Update()
    {
        Observe();
    }
}

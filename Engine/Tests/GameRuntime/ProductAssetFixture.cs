using Cue;

[NativeBase("Native/StreamProductRoomProbe.h", "validation::StreamProductRoomProbe")]
[Script("test.StreamProductRoom", "Stream Product Room", 1)]
public sealed class StreamProductRoom : Behaviour
{
    // 観測ログやフレーム境界の検査にはテスト専用のネイティブ処理を使う
    [NativeCall("observe")]
    private extern void Observe();

    protected override void Update()
    {
        Observe();
    }
}

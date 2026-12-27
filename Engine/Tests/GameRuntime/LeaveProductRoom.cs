using Cue;

[NativeBase("Native/LeaveProductRoomProbe.h", "validation::LeaveProductRoomProbe")]
[Script("test.LeaveProductRoom", "Leave Product Room", 1)]
public sealed class LeaveProductRoom : Behaviour
{
    // 観測ログやフレーム境界の検査にはテスト専用のネイティブ処理を使う
    [NativeCall("observe")]
    private extern void Observe();

    protected override void Update()
    {
        Observe();
    }
}

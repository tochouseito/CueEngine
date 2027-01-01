using Cue;

[Script("test.Formation", "Formation", 1)]
public sealed class Formation : Behaviour
{
    [Property("left", "Left weapon")]
    private ObjectRef left;
    [Property("right", "Right weapon")]
    private ObjectRef right;

    // 名前が同じ子でも、この配置の左右それぞれに参照が再割り当てされていることを確認する
    public int Check(int x)
    {
        var a = WorldPosition(Resolve(left));
        var b = WorldPosition(Resolve(right));
        if (a.X != x - 1f || b.X != x + 1f || a.Y != b.Y || a.Z != 1f || b.Z != 1f)
        {
            throw new System.Exception("Placement or variant mismatch");
        }
        if (a.Y == 1f) return 1;
        if (a.Y == 2f) return 2;
        throw new System.Exception("Unexpected weapon height");
    }
}

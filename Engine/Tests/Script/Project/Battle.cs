using System;
using Cue;

[Script("test.Battle", "Battle", 1)]
public sealed class Battle : Behaviour
{
    public event Action<int> Hit;

    public int Damage(int power, int defense)
    {
        if (power < defense) return 0;
        return power - defense;
    }

    public void Attack(int damage)
    {
        Hit?.Invoke(damage);
    }

    protected override void Start()
    {
        int total = 0;
        for (int i = 0; i < 5; ++i)
        {
            if (i == 2) continue;
            total += Damage(i + 2, 1);
        }
        while (total < 15)
        {
            ++total;
            if (total == 14) break;
        }
        switch (total)
        {
            case 14:
                if (Damage(1, 2) != 0) throw new Exception("early return");
                break;
            default:
                throw new Exception("iteration");
        }

        // 行ベクトルの回転と平行移動。追従位置を半分の距離だけ補間する
        var axis = MathUtil.Normalize(new Float3(0f, 2f, 0f));
        var turn = Quaternion.AngleAxis(MathUtil.Radians(90f), axis);
        var facing = Quaternion.Slerp(Quaternion.Identity, turn, 1f);
        var x = new Float3(1f, 0f, 0f);
        var offset = new Float3(0f, 0f, 4f);
        var world = Matrix4x4.Rotation(facing) * Matrix4x4.Translation(offset);
        var follow = MathUtil.Lerp(offset, world.TransformPoint(x), 0.5f);
        if (MathUtil.Length(follow - new Float3(0f, 0f, 3.5f)) > 0.0001f ||
            MathUtil.Length(world.Inverse().TransformPoint(world.TransformPoint(x)) - x) > 0.0001f ||
            MathUtil.Length(facing.Rotate(x) - world.TransformDirection(x)) > 0.0001f)
            throw new Exception("pose");
        SetRandomSeed(42ul);
        var first = RandomRange(-100, 100);
        SetRandomSeed(42ul);
        if (first != RandomRange(-100, 100) || RandomRange(3, 3) != 3)
            throw new Exception("seed");
        Report(0u, "battle-start");
    }
}

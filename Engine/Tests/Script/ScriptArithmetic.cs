using System;
using Cue;

[Script("test.Arithmetic", "Arithmetic", 1)]
public sealed class ScriptArithmetic : Behaviour
{
    protected override void Start()
    {
        // StateCount は生成コードのヒープを観測する。右辺と第 2 引数の評価は生成後に行う
        var sum = new State(1).Value + StateCount;
        var maximum = MathF.Max(new State(2).Value == 2.0 ? 0f : -1f, StateCount);
        if (sum != 2.0 || maximum != 2f)
        {
            throw new Exception("operand order");
        }
        // 代入先が一度だけ生成されてから右辺が始まる。逆順ならゼロ除算になる
        int zero = 0;
        new State(3).Value = StateCount == 3ul ? 1 : 1 / zero;
        if (StateCount != 3ul)
        {
            throw new Exception("assignment order");
        }
    }

    protected override void Update()
    {
        // 実行時に int と uint を混ぜると比較も四則演算も long に昇格する
        int negative = -1;
        uint limit = 1u;
        if (!(negative < limit) || limit <= negative || negative + limit != 0L ||
            negative * limit != -1L || negative / limit != -1L || limit - negative != 2L)
        {
            throw new Exception("numeric promotion");
        }
        int high = int.MaxValue;
        high += 1;
        long wide = long.MaxValue;
        wide += 1L;
        uint small = 0u;
        small -= 1u;
        if (high != int.MinValue || -high != int.MinValue || high - 1 != int.MaxValue ||
            high * 2 != 0 || wide != long.MinValue || small != uint.MaxValue)
        {
            throw new Exception("unchecked integers");
        }

        // 短絡評価と条件演算子では選ばれなかった式を実行しない
        int zero = 0;
        var selected = limit != 0u ? 4 : 1 / zero;
        if (selected != 4 || (limit == 0u && 1 / zero != 0))
        {
            throw new Exception("short circuit");
        }
    }

    protected override void OnEnable()
    {
        int divisor = 0;
        int minimum = int.MinValue;
        int minusOne = -1;
        // 両引数とも失敗する場合は、先に書いた式の例外が届く
        var result = MathF.Max(1 / divisor, minimum / minusOne);
    }

    protected override void OnDisable()
    {
        int minimum = int.MinValue;
        int minusOne = -1;
        minimum /= minusOne;
    }
}

using Cue;

[Script("test.Observer", "Observer", 1)]
public sealed class Observer : Behaviour
{
    private Battle source;
    private int damage;

    private void Received(int amount)
    {
        if (amount < 0) source.Attack(amount);
        damage += amount;
    }

    protected override void OnEnable()
    {
        source = GetScript<Battle>(Self(), "3ce1feb2-e711-4ca3-9698-2b32e0d9637c");
        if (source == null || GetScript<Battle>(Self()) != null)
            throw new System.Exception("multiple instances");
        source.Hit += Received;
        source.Hit += Received;
    }

    protected override void Update()
    {
        if (IsAlive(FindByName("Zero")))
        {
            var unit = MathUtil.Normalize(new Float3(0f, 0f, 0f));
            Report(1u, "unexpected normalization");
        }
        if (IsAlive(FindByName("Recursive"))) source.Attack(-1);
        damage = 0;
        source.Attack(source.Damage(12, 3));
        if (damage != 9) throw new System.Exception("subscription");
        source.Hit -= Received;
        source.Attack(1);
        if (damage != 9) throw new System.Exception("disconnect");
        source.Hit += Received;
        Report(0u, "observer-ok");
    }
}

using System;
using Cue;

[Script("game.DungeonEnemy", "Dungeon Guard", 1)]
public sealed class DungeonEnemy : Behaviour
{
    [Property("player", "Player")] private ObjectRef player;
    [Property("visual", "Visual")] private ObjectRef visual;
    [Property("roomLimitZ", "Room limit Z")] private float roomLimitZ = 2.45f;
    [Property("attackWindup", "Attack windup seconds")] private float attackWindup;
    [Property("experience", "Experience reward")] private double experience = 10.0;
    [Property("requiresGate", "Wait for the gate")] private bool requiresGate;

    private Float3 spawn;
    private uint attempt;
    private uint lastAttack;
    private int hp;
    private float cooldown;
    private bool windingUp;

    protected override void Start()
    {
        RequireObject(visual);
        spawn = Transform.Position;
    }

    protected override void Update()
    {
        var run = GetScript<DungeonRun>(player);
        var current = run.Attempt();
        if (current != attempt)
        {
            attempt = current;
            lastAttack = run.StrikeSequence();
            hp = run.EnemyHp();
            cooldown = 0.45f;
            windingUp = false;
            Transform.Position = spawn;
            SetActive(Resolve(visual), true);
            return;
        }
        if (hp <= 0 || !run.CanFight())
        {
            return;
        }
        if (requiresGate && !run.GateOpen())
        {
            lastAttack = run.StrikeSequence();
            return;
        }

        var target = WorldPosition(Resolve(player));
        var here = WorldPosition(Self());
        var dx = target.X - here.X;
        var dz = target.Z - here.Z;
        var range = MathF.Sqrt(dx * dx + dz * dz);
        // 同じ一振りを番人一体につき一度だけ消費する
        if (lastAttack != run.StrikeSequence())
        {
            lastAttack = run.StrikeSequence();
            if (target.Z <= roomLimitZ && range <= run.StrikeRange())
            {
                hp -= run.StrikeDamage();
                run.StrikeHit();
                if (hp <= 0)
                {
                    SetActive(Resolve(visual), false);
                    run.GuardDefeated(ClampToInt(experience, 0, 1000000));
                    return;
                }
            }
        }

        var noticeRange = 4.2f;
        var meleeRange = 0.86f;
        if (windingUp)
        {
            cooldown = MathF.Max(0f, cooldown - DeltaTime);
            if (cooldown == 0f)
            {
                windingUp = false;
                cooldown = run.AttackInterval();
                if (target.Z <= roomLimitZ && range <= meleeRange + 0.15f)
                {
                    run.AttackPlayer();
                }
            }
            return;
        }
        if (target.Z > roomLimitZ || range > noticeRange)
        {
            return;
        }

        cooldown = MathF.Max(0f, cooldown - DeltaTime);
        if (range > meleeRange)
        {
            // 丸め誤差で攻撃範囲の外に停止しないよう、少し内側を目指す
            var chaseSpeed = 1.2f;
            var stopRange = 0.80f;
            var step = MathF.Min(range - stopRange, chaseSpeed * DeltaTime) / range;
            Transform.Translate(dx * step, 0f, dz * step);
        }
        else if (cooldown == 0f)
        {
            if (attackWindup > 0f)
            {
                windingUp = true;
                cooldown = attackWindup;
                run.WarnAttack();
            }
            else
            {
                cooldown = run.AttackInterval();
                run.AttackPlayer();
            }
        }
    }
}

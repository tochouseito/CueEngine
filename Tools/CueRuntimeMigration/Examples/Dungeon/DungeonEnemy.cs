using System;
using Cue;

[Script("game.DungeonEnemy", "Dungeon Guard", 1)]
[NativeBase("Native/DungeonEnemy.h", "game::DungeonEnemy")]
public sealed class DungeonEnemy : Behaviour
{
    [Property("player", "Player")] private ObjectRef player;
    [Property("visual", "Visual")] private ObjectRef visual;
    [Property("roomLimitZ", "Room limit Z")] private float roomLimitZ = 2.45f;
    [Property("attackWindup", "Attack windup seconds")] private float attackWindup;
    [Property("experience", "Experience reward")] private double experience = 10.0;
    [Property("requiresGate", "Wait for the gate")] private bool requiresGate;

    private uint attempt;
    private uint lastAttack;
    private int hp;
    private float cooldown;
    private bool windingUp;

    protected override void Start()
    {
        RequireObject(visual);
        SaveSpawn();
    }

    protected override void Update()
    {
        var current = ReadCombatState(player);
        if (current != attempt)
        {
            attempt = current;
            lastAttack = StrikeSequence();
            hp = EnemyHp();
            cooldown = 0.45f;
            windingUp = false;
            RestoreSpawn();
            SetVisible(visual, true);
            return;
        }
        if (hp <= 0 || !CanFight())
        {
            return;
        }
        if (requiresGate && !GateOpen())
        {
            lastAttack = StrikeSequence();
            return;
        }

        var target = TargetPosition(player);
        var here = CurrentPosition();
        var dx = target.X - here.X;
        var dz = target.Z - here.Z;
        var range = MathF.Sqrt(dx * dx + dz * dz);
        // 同じ一振りを番人一体につき一度だけ消費する
        if (lastAttack != StrikeSequence())
        {
            lastAttack = StrikeSequence();
            if (target.Z <= roomLimitZ && range <= StrikeRange())
            {
                hp -= StrikeDamage();
                StrikeHit(player);
                if (hp <= 0)
                {
                    SetVisible(visual, false);
                    GuardDefeated(player, experience);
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
                cooldown = AttackInterval();
                if (target.Z <= roomLimitZ && range <= meleeRange + 0.15f)
                {
                    AttackPlayer(player);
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
                WarnAttack(player);
            }
            else
            {
                cooldown = AttackInterval();
                AttackPlayer(player);
            }
        }
    }

    [NativeCall("require_object")] private extern void RequireObject(ObjectRef target);
    [NativeCall("save_spawn")] private extern void SaveSpawn();
    [NativeCall("read_combat_state")] private extern uint ReadCombatState(ObjectRef target);
    [NativeCall("strike_sequence")] private extern uint StrikeSequence();
    [NativeCall("enemy_hp")] private extern int EnemyHp();
    [NativeCall("restore_spawn")] private extern void RestoreSpawn();
    [NativeCall("set_visible")] private extern void SetVisible(ObjectRef target, bool visible);
    [NativeCall("can_fight")] private extern bool CanFight();
    [NativeCall("gate_open")] private extern bool GateOpen();
    [NativeCall("target_position")] private extern Float3 TargetPosition(ObjectRef target);
    [NativeCall("current_position")] private extern Float3 CurrentPosition();
    [NativeCall("strike_range")] private extern float StrikeRange();
    [NativeCall("strike_damage")] private extern int StrikeDamage();
    [NativeCall("strike_hit")] private extern void StrikeHit(ObjectRef target);
    [NativeCall("guard_defeated")] private extern void GuardDefeated(ObjectRef target, double reward);
    [NativeCall("attack_interval")] private extern float AttackInterval();
    [NativeCall("attack_player")] private extern void AttackPlayer(ObjectRef target);
    [NativeCall("warn_attack")] private extern void WarnAttack(ObjectRef target);
}

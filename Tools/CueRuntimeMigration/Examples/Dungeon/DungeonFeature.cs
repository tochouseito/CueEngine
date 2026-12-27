using System;
using Cue;

[Script("game.DungeonFeature", "Dungeon Gate or Trap", 1)]
[NativeBase("Native/DungeonFeature.h", "game::DungeonFeature")]
public sealed class DungeonFeature : Behaviour
{
    private enum Kind
    {
        [Option("gate", "Locked gate")] Gate,
        [Option("trap", "Floor trap")] Trap
    }

    [Property("player", "Player")] private ObjectRef player;
    [Property("barrier", "Gate collider and mesh")] private ObjectRef barrier;
    [Property("openSound", "Gate opening sound")] private AudioRef openSound;
    [Property("kind", "Kind")] private Kind kind = Kind.Gate;
    [Property("damage", "Trap damage")] private double damage = 4.0;
    [Property("interval", "Trap interval")] private float interval = 1f;

    private uint attempt;
    private float remaining;

    protected override void Start()
    {
        RequireObject(player);
        if (kind == Kind.Gate)
        {
            RequireObject(barrier);
        }
        interval = MathF.Min(60f, MathF.Max(0.1f, interval));
    }

    protected override void Update()
    {
        var current = ReadCombatState(player);
        if (current != attempt)
        {
            attempt = current;
            remaining = 0f;
            if (kind == Kind.Gate)
            {
                SetVisible(barrier, true);
            }
        }
        if (CanFight() && kind == Kind.Trap)
        {
            remaining = MathF.Max(0f, remaining - DeltaTime);
        }
    }

    protected override void OnCollisionEnter(Collision hit)
    {
        Activate(hit);
    }

    protected override void OnCollisionStay(Collision hit)
    {
        Activate(hit);
    }

    private void Activate(Collision hit)
    {
        if (!hit.IsTrigger || !IsOther(hit, player))
        {
            return;
        }

        if (kind == Kind.Gate)
        {
            if (UnlockGate(player))
            {
                // 見た目と衝突形状を一緒に無効化し、開いたときだけ効果音を鳴らす
                SetVisible(barrier, false);
                PlayOpenSound(openSound);
            }
        }
        else if (remaining == 0f && ApplyTrap(player, damage))
        {
            // ポーズ中の接触を消費せず、実際にダメージが発生した時点から数える
            remaining = interval;
        }
    }

    [NativeCall("require_object")] private extern void RequireObject(ObjectRef target);
    [NativeCall("read_combat_state")] private extern uint ReadCombatState(ObjectRef target);
    [NativeCall("set_visible")] private extern void SetVisible(ObjectRef target, bool visible);
    [NativeCall("can_fight")] private extern bool CanFight();
    [NativeCall("unlock_gate")] private extern bool UnlockGate(ObjectRef target);
    [NativeCall("play_open_sound")] private extern void PlayOpenSound(AudioRef clip);
    [NativeCall("apply_trap")] private extern bool ApplyTrap(ObjectRef target, double amount);
}

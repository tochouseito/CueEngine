using Cue;

[Script("game.DungeonPickup", "Dungeon Pickup", 1)]
[NativeBase("Native/DungeonPickup.h", "game::DungeonPickup")]
public sealed class DungeonPickup : Behaviour
{
    private enum Item
    {
        [Option("potion", "Recovery potion")] Potion,
        [Option("salvage", "Salvage")] Salvage,
        [Option("key", "Vault key")] Key
    }

    [Property("player", "Player")] private ObjectRef player;
    [Property("visual", "Visual")] private ObjectRef visual;
    [Property("item", "Item")] private Item item = Item.Potion;

    private uint attempt;
    private bool collected;

    protected override void Update()
    {
        var current = ReadCombatState(player);
        if (current != attempt)
        {
            attempt = current;
            collected = false;
            SetVisible(visual, true);
        }
    }

    protected override void OnCollisionEnter(Collision hit)
    {
        Collect(hit);
    }

    protected override void OnCollisionStay(Collision hit)
    {
        // 範囲内で最後の番人を倒した場合も、条件を満たしてから一度だけ受け取る
        Collect(hit);
    }

    private void Collect(Collision hit)
    {
        if (collected || !hit.IsTrigger || !IsOther(hit, player))
        {
            return;
        }
        if (item == Item.Salvage)
        {
            collected = CollectSalvage(player);
        }
        else if (item == Item.Key)
        {
            collected = CollectKey(player);
        }
        else
        {
            collected = CollectPotion(player);
        }
        if (collected)
        {
            SetVisible(visual, false);
        }
    }

    [NativeCall("read_combat_state")] private extern uint ReadCombatState(ObjectRef target);
    [NativeCall("set_visible")] private extern void SetVisible(ObjectRef target, bool visible);
    [NativeCall("collect_salvage")] private extern bool CollectSalvage(ObjectRef target);
    [NativeCall("collect_key")] private extern bool CollectKey(ObjectRef target);
    [NativeCall("collect_potion")] private extern bool CollectPotion(ObjectRef target);
}

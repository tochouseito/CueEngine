using Cue;

[Script("game.DungeonPickup", "Dungeon Pickup", 1)]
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
        var run = GetScript<DungeonRun>(player);
        var current = run.Attempt();
        if (current != attempt)
        {
            attempt = current;
            collected = false;
            SetActive(Resolve(visual), true);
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
        var run = GetScript<DungeonRun>(player);
        if (item == Item.Salvage)
        {
            collected = run.CollectSalvage();
        }
        else if (item == Item.Key)
        {
            collected = run.CollectKey();
        }
        else
        {
            collected = run.CollectPotion();
        }
        if (collected)
        {
            SetActive(Resolve(visual), false);
        }
    }
}

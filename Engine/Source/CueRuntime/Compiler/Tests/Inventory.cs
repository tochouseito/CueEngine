using System;
using System.Collections.Generic;
using Cue;

// class の参照を struct、配列、List、Dictionary 経由で保持する
public sealed class InventoryItem
{
    public int Id;
    public string Name { get; set; }
    public InventoryItem Partner;
    public List<InventoryItem> Friends;
}

public struct InventorySlot
{
    public InventoryItem Item;
    public int Count;
}

[Script("test.Inventory", "Inventory", 1)]
public sealed class Inventory : Behaviour
{
    private List<InventorySlot> slots = new();
    private Dictionary<int, InventoryItem> items = new Dictionary<int, InventoryItem>();
    private InventoryItem[] equipped = new InventoryItem[2];
    private int[] costs = { 10, 15 };
    private bool verified;

    protected override void Start()
    {
        var sword = new InventoryItem { Id = 1, Name = "剣", Friends = new List<InventoryItem>() };
        var shield = new InventoryItem { Id = 2, Name = "盾" };
        sword.Friends.Add(shield);
        shield.Partner = sword;
        var slot = new InventorySlot { Item = sword, Count = 1 };
        slots.Add(slot);
        slot.Count += 2;
        slot.Item.Name = "鉄の剣";
        equipped[0] = sword;
        items.Add(sword.Id, sword);
        items[shield.Id] = shield;
        if (slots[0].Count != 1 || slots[0].Item.Name != "鉄の剣" || !items.ContainsKey(2))
        {
            throw new Exception("コピーと参照の判定に失敗");
        }
        if (!items.TryGetValue(1, out var found) || found != equipped[0])
        {
            throw new Exception("検索に失敗");
        }

        int total = 0;
        foreach (var pair in items)
        {
            if (pair.Key != pair.Value.Id) throw new Exception("キーと値が不一致");
            total += costs[pair.Key - 1];
        }
        if (total != 25 || !items.Remove(2) || items.Count != 1) throw new Exception("列挙または削除に失敗");
        items.Clear();
        equipped[0] = null;
        // このローカル循環だけは Start 終了時点で回収される
        var unused = new InventoryItem();
        unused.Partner = unused;
    }

    protected override void Update()
    {
        if (verified) return;
        // 残った経路は List → struct → class → List → class → 同じ class
        foreach (var slot in slots)
        {
            if (slot.Item.Friends[0].Partner != slot.Item) throw new Exception("循環内の値が消失");
        }
        if (slots.Count != 1 || equipped.Length != 2) throw new Exception("配列の要素数が不正");
        int count = 0;
        foreach (var cost in costs)
        {
            count += cost;
        }
        slots.RemoveAt(0);
        if (slots.Count != 0 || count != 25) throw new Exception("所持品の更新に失敗");
        verified = true;
    }
}

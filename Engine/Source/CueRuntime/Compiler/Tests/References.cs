using System;
using Cue;

[Script("test.References", "State", 1)]
public sealed class References : Behaviour
{
    private State root = new State(5);
    private State spare;
    private bool detached;

    protected override void Start()
    {
        // root と child の循環を作り、同じ child を別フィールドからも参照する
        var child = new State(2);
        root.Next = child;
        child.Next = root;
        spare = child;
        if (root.Next.Next != root || spare.Value != 2)
        {
            throw new Exception("shared state");
        }
        var temporary = new State();
        temporary.Other = temporary;
    }

    protected override void Update()
    {
        if (!detached)
        {
            // Start のローカル変数だけが参照した循環は回収済み。spare からは両方が生存する
            if (StateCount != 2 || root == null || spare.Next.Value != 5)
            {
                throw new Exception("roots");
            }
            var saved = root;
            root = null;
            saved.Value += 1;
            if (spare.Next.Value != 6)
            {
                throw new Exception("alias");
            }
            detached = true;
        }
        else
        {
            if (StateCount != 2 || spare == null || spare.Next.Next != spare)
            {
                throw new Exception("remaining root");
            }
            spare = null;
        }
    }

    protected override void OnDisable()
    {
        if (StateCount != 0 || root != null || spare != null)
        {
            throw new Exception("cycle retained");
        }
        root = new State(10);
        root.Next = root;
        root = null;
        throw new Exception("intentional failure");
    }

    protected override void OnEnable()
    {
        if (StateCount != 0)
        {
            throw new Exception("unwind");
        }
        root.Value = 1;
    }
}

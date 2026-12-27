using System;
using Cue;

[Script("test.CueRuntime", "Callback", 1)]
public sealed class Callback : Behaviour
{
    [Property("weight", "Weight", 0, 1)]
    private float weight = 0.5f;
    private float counter;

    protected override void Start()
    {
        counter = weight;
    }

    protected override void Update()
    {
        counter += weight;
        if (counter >= 1.5f)
        {
            throw new Exception("callback limit");
        }
    }
}

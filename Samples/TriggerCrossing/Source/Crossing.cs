using Cue;

[Script("sample.Crossing", "Trigger Crossing", 1)]
public sealed class Crossing : Behaviour
{
    private int tick;
    private int events;

    protected override void Start()
    {
        SetMainCamera("Camera");
    }

    protected override void Update()
    {
        // 最初の Tick で物理ワールドに登録した後、両端がセンサーの外になる距離を移動する
        tick += 1;
        if (tick == 2)
        {
            Transform.Position.X = 6f;
        }
        if (tick == 4)
        {
            // 進入と退出がそれぞれ一度ずつ発生すれば、右上の目印に揃う
            Transform.Position.Y = events;
            if (events == 4)
            {
                Report(0, "Crossing: four events");
            }
            else
            {
                Report(1, "Crossing: unexpected event count");
            }
        }
    }

    protected override void OnCollisionEnter(Collision collision)
    {
        if (collision.IsTrigger)
        {
            events += 1;
            Report(0, "Crossing: enter");
        }
    }

    protected override void OnCollisionExit(Collision collision)
    {
        if (collision.IsTrigger)
        {
            events += 1;
            Report(0, "Crossing: exit");
        }
    }
}

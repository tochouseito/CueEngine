using Cue;

[Script("game.PickupTrigger", "Area Trigger", 1)]
public sealed class PickupTrigger : Behaviour
{
    private enum Area
    {
        [Option("pickup", "Pickup")] Pickup,
        [Option("entrance", "Entrance")] Entrance
    }

    [Property("player", "Player")]
    private ObjectRef player;
    [Property("area", "Area")]
    private Area area = Area.Pickup;

    private bool inside;
    private float exitSeconds;

    protected override void Update()
    {
        // 先に破棄された Object は Exit 通知で解決できないため、毎 Tick 生存も確認する
        if (inside && !Exists(player))
        {
            Leave();
        }
        var entrance = area == Area.Entrance;
        var y = entrance ? 0.12f : 0.045f;
        if (inside)
        {
            Label(0.03f, y, 0.36f, 0.065f, entrance ? "入口の範囲に入った" : "拾得範囲に入った");
        }
        else if (exitSeconds > 0f)
        {
            Label(0.03f, y, 0.36f, 0.065f, entrance ? "入口の範囲から出た" : "拾得範囲から出た");
            exitSeconds -= DeltaTime;
        }
    }

    protected override void OnDisable()
    {
        inside = false;
        exitSeconds = 0f;
    }

    protected override void OnCollisionEnter(Collision collision)
    {
        Enter(collision);
    }

    protected override void OnCollisionStay(Collision collision)
    {
        // 再有効化時に範囲内にいれば、次の Stay で表示を復帰する
        Enter(collision);
    }

    protected override void OnCollisionExit(Collision collision)
    {
        if (inside && collision.IsTrigger && IsOther(collision, player))
        {
            Leave();
        }
    }

    private void Enter(Collision collision)
    {
        if (!inside && collision.IsTrigger && IsOther(collision, player))
        {
            inside = true;
            exitSeconds = 0f;
            Report(0, area == Area.Entrance ? "Entrance trigger entered" : "Pickup trigger entered");
        }
    }

    private void Leave()
    {
        inside = false;
        exitSeconds = 1.5f;
        Report(0, area == Area.Entrance ? "Entrance trigger exited" : "Pickup trigger exited");
    }
}

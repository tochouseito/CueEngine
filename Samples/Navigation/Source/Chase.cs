using Cue;

[Script("sample.Chase", "Navigation", 1)]
public sealed class Chase : Behaviour
{
    private bool sent;

    protected override void Start()
    {
        // 座標はワールド空間で指定する。直線上の障害物は NavMesh が考慮する
        SetMainCamera("Camera");
        NavigateTo(8f, 0f, 0f);
    }

    protected override void Update()
    {
        // 出発地点と目的地を切り替え、停止や再要求も確認する
        if (Input.WasPressed(GameKey.A))
        {
            NavigateTo(-8f, 0f, 0f);
            sent = false;
        }
        if (Input.WasPressed(GameKey.D))
        {
            NavigateTo(8f, 0f, 0f);
            sent = false;
        }
        if (Input.WasPressed(GameKey.Space))
        {
            StopNavigation();
        }
        if (!sent && HasArrived())
        {
            Report(0, "Navigation.arrived");
            sent = true;
        }
        if (!sent && IsUnreachable())
        {
            Report(1, "Navigation.unreachable");
            sent = true;
        }
    }
}

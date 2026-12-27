using Cue;

[Script("sample.Traverse", "Traverse", 1)]
public sealed class Traverse : Behaviour
{
    [Property("annex", "Destination scene")]
    private SceneRef annex;
    private SceneRequest request;
    private bool moving;
    private bool blocked;
    private bool arrived;

    protected override void Start()
    {
        // 移動先には Agent がいない。同じ接続グループの床だけが起動 Scene とつながる
        SetMainCamera("Camera");
        request = LoadScene(annex);
    }

    protected override void Update()
    {
        if (arrived)
        {
            return;
        }
        if (!moving)
        {
            if (SceneStatus(request) == SceneLoadState.Ready)
            {
                // この一度だけ要求する。壁が開いた後の再探索はエンジンが行う
                NavigateTo(9f, 1.5f, 0f);
                Report(0, "NavigationLinks.requested");
                moving = true;
            }
            return;
        }
        if (!blocked && IsUnreachable())
        {
            Report(0, "NavigationLinks.blocked");
            blocked = true;
        }
        if (HasArrived())
        {
            Report(0, "NavigationLinks.arrived");
            arrived = true;
        }
    }
}

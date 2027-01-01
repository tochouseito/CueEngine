using Cue;

// カメラ、標的、遮蔽物は Inspector で割り当てる。同じ Scene を Play と製品 App で使う
[Script("sample.Aim", "Camera aim", 1)]
public sealed class Aim : Behaviour
{
    [Property("alternate", "Alternate camera")]
    private ObjectRef alternate;
    [Property("path", "Target path")]
    private ObjectRef path;
    [Property("target", "Target")]
    private ObjectRef target;
    [Property("cover", "Cover")]
    private ObjectRef cover;
    [Property("backstop", "Backstop")]
    private ObjectRef backstop;

    private double elapsed;
    private int phase;
    private string lastStatus = "";

    protected override void Start()
    {
        SetMainCamera();
        SetBaseColor(Resolve(target), new Float3(0.12f, 0.85f, 0.32f), 1f);
        SetBaseColor(Resolve(cover), new Float3(0.95f, 0.32f, 0.07f), 1f);
        SetBaseColor(Resolve(backstop), new Float3(0.05f, 0.09f, 0.16f), 1f);
    }

    protected override void Update()
    {
        // 物理更新に先立って標的を移動する。各段階で遮蔽、画面端、画面外を一往復する
        var next = elapsed + DeltaTime;
        var travel = TravelSpline(Resolve(path), elapsed, next);
        SetPosition(Resolve(target), travel.Position);
        elapsed = next;
        if (elapsed >= 6.0)
        {
            elapsed -= 6.0;
            phase = 0;
            SetMainCamera();
        }
        else if (phase == 0 && elapsed >= 2.0)
        {
            phase = 1;
            SetMainCamera(Resolve(alternate), 2.0);
        }
        else if (phase == 1 && elapsed >= 4.0)
        {
            phase = 2;
            PlayCameraShake(new Float3(0.07f, 0.05f, 0f), new Float3(0.45f, 0.75f, 1.25f), 5.0, 2.0, 0.0);
        }
    }

    protected override void LateUpdate()
    {
        // 標的の中心が見えている場合だけ水色の枠を出す。手前に遮蔽物があればロックしない
        var moving = Resolve(target);
        var pose = GetComponent<TransformComponent>(moving);
        var projected = WorldToScreenPoint(pose.Position);
        var tracking = "Offscreen";
        if (projected.IsValid && projected.IsInFrustum)
        {
            var sight = ScreenPointToRay(projected.Position);
            var first = Raycast(sight.Origin, sight.Direction, 60f);
            tracking = "Occluded";
            if (first.HasHit && SameObject(first.Object, moving))
            {
                tracking = "Visible";
                UiRectOutline(projected.Position.X - 0.03f, projected.Position.Y - 0.045f, 0.06f, 0.09f,
                              new UIColor(0.1f, 0.9f, 1f), 2f, 10u);
            }
        }

        // 白い十字は入力座標、色付きの点は物理が返した最初の命中位置から別々に描く
        var hitName = "Outside";
        var mismatch = false;
        if (Input.HasPointer())
        {
            var p = Input.Pointer();
            var ray = ScreenPointToRay(p);
            hitName = "Miss";
            if (ray.IsValid)
            {
                var white = new UIColor(1f, 1f, 1f);
                UiDrawLine(new Float2(p.X - 0.02f, p.Y), new Float2(p.X + 0.02f, p.Y), white, 2f, 20u);
                UiDrawLine(new Float2(p.X, p.Y - 0.03f), new Float2(p.X, p.Y + 0.03f), white, 2f, 20u);
                var hit = Raycast(ray.Origin, ray.Direction, 60f);
                if (hit.HasHit)
                {
                    var point = WorldToScreenPoint(hit.Position);
                    if (point.IsValid && point.IsInFrustum)
                    {
                        var color = new UIColor(1f, 1f, 1f);
                        hitName = "Other";
                        if (SameObject(hit.Object, moving))
                        {
                            color = new UIColor(0.25f, 1f, 0.25f);
                            hitName = "Target";
                        }
                        else if (SameObject(hit.Object, Resolve(cover)))
                        {
                            color = new UIColor(1f, 0.65f, 0.1f);
                            hitName = "Cover";
                        }
                        else if (SameObject(hit.Object, Resolve(backstop)))
                        {
                            color = new UIColor(0.25f, 0.55f, 1f);
                            hitName = "Backstop";
                        }
                        UiRect(point.Position.X - 0.005f, point.Position.Y - 0.008f, 0.01f, 0.016f, color, 21u);
                        var dx = point.Position.X - p.X;
                        var dy = point.Position.Y - p.Y;
                        mismatch = dx * dx + dy * dy > 0.00001f * 0.00001f;
                    }
                }
            }
        }

        // 状態の変化だけを記録する。ずれが正規化座標で 0.00001 を超えた場合は別に通知する
        var mode = phase == 0 ? "Rail" : (phase == 1 ? "Blend" : "Shake");
        var status = mode + "  |  " + hitName + "  |  " + tracking;
        Label(0.02f, 0.03f, 0.7f, 0.075f, status);
        if (status != lastStatus)
        {
            Report(0, "Aim " + status);
            lastStatus = status;
        }
        if (mismatch)
        {
            Report(1, "Aim projection mismatch");
        }
    }
}

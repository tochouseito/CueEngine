using Cue;

[Script("check.SceneDriver", "Scene driver", 1)]
public sealed class SceneDriver : Behaviour
{
    [Property("room", "Room")]
    private SceneRef room;
    [Property("marker", "Marker")]
    private PrefabRef marker;
    [Property("target", "Target")]
    private ObjectRef target;
    [Property("model", "Model")]
    private ModelRef model;
    [Property("paint", "Paint")]
    private MaterialRef paint;
    private int visualStage;
    private SceneRequest ticket;
    private GameObject previousInstance;
    private int stage;
    private float elapsed;
    private double railTime;
    private int gateHits;
    private bool checkedPointer;
    private int lastScreenX;

    protected override void Start()
    {
        // 未選択時には Editor の視点や任意の Camera で代用しない
        ClearMainCamera();
        if (ScreenPointToRay(new Float2(0.5f, 0.5f)).IsValid || WorldToScreenPoint(new Float3(0f, 0f, 0f)).IsValid)
        {
            throw new System.Exception("Unexpected fallback camera");
        }
        SetMainCamera();
        // カメラは (0,0,4) から -Z を向く。縦画角 60 度のため Y は表示比によらない
        var projected = WorldToScreenPoint(new Float3(1f, 1f, 0f));
        var ray = ScreenPointToRay(projected.Position);
        var behind = WorldToScreenPoint(new Float3(0f, 0f, 5f));
        if (!projected.IsValid || !projected.IsInFrustum || projected.Depth != 4f ||
            projected.Position.Y < 0.28348f || projected.Position.Y > 0.28350f ||
            behind.IsValid || behind.Depth != -1f || !ray.IsValid || ray.Origin.Z != 4f ||
            ray.Direction.X < 0.23569f || ray.Direction.X > 0.23572f ||
            ray.Direction.Y < 0.23569f || ray.Direction.Y > 0.23572f ||
            ray.Direction.Z < -0.94282f || ray.Direction.Z > -0.94280f)
        {
            throw new System.Exception("Game camera projection");
        }
        Report(0, "Camera World=(1,1,0) Depth=4 Ray=(1,1,-4) normalized");
        // 起動 Scene の描画対象を変更し、追加した Room 側の同種の Component は変更しない
        SetPointLight(target, new Float3(1f, 0.3f, 0.1f), 1f, 4f);
        SetLine(target, new Float3(-1f, -1f, 0f), new Float3(1f, -1f, 0f), new Float3(1f, 1f, 0f), 1f);
        ReplaceModel(target, model);
        CancelModelChange(target);
        if (ModelStatus(target) == 6)
        {
            Report(0, "M26 Visual cancelled");
        }
        ReplaceModel(target, model);
        Report(0, "M26 Start active");
        var cancelled = LoadScene(room);
        CancelSceneLoad(cancelled);
        if (SceneStatus(cancelled) == SceneLoadState.Cancelled)
        {
            Report(0, "M26 Room cancelled");
        }
        ticket = SpawnPrefab(marker);
    }

    protected override void Update()
    {
        // Windows 製品 App と Game View で同じ照準・同じ目標を比較できるよう、表示変更時だけ記録する
        if (stage == 0)
        {
            var markerPoint = WorldToScreenPoint(new Float3(1f, 1f, 0f));
            var screenX = ClampToInt(markerPoint.Position.X * 1000000.0, 0, 1000000);
            if (screenX != lastScreenX)
            {
                var aim = ScreenPointToRay(new Float2(0.75f, 0.25f));
                var aimX = ClampToInt(aim.Direction.X * 1000000.0, 0, 1000000);
                var aimY = ClampToInt(aim.Direction.Y * 1000000.0, 0, 1000000);
                Report(0, "Camera x1e6 ScreenX=" + screenX.ToString() + " RayX=" + aimX.ToString() + " RayY=" + aimY.ToString());
                lastScreenX = screenX;
            }
        }
        // 埋め込み Play から 4:3 の描画領域へ変更後、右上寄りの点を送る
        if (!checkedPointer && Input.HasPointer() && Input.Pointer().X == 0.75f && Input.Pointer().Y == 0.25f)
        {
            var pointerRay = ScreenPointToRay(Input.Pointer());
            var point = WorldToScreenPoint(new Float3(1f, 1f, 0f));
            if (pointerRay.IsValid && point.IsValid && point.Position.X > 0.66237f && point.Position.X < 0.66239f &&
                pointerRay.Direction.X > 0.34683f && pointerRay.Direction.X < 0.34686f &&
                pointerRay.Direction.Y > 0.26012f && pointerRay.Direction.Y < 0.26015f)
            {
                checkedPointer = true;
                Report(0, "Camera Pointer=(0.75,0.25) Aspect=4:3");
            }
        }
        // 4 は描画用 Snapshot への反映を表す。反映まで元のモデルと材質を維持する
        if (visualStage == 0 && ModelStatus(target) == 4)
        {
            Report(0, "M26 Visual model");
            SetMaterialSlot(target, 0, paint);
            visualStage = 1;
        }
        if (visualStage == 1 && MaterialSlotStatus(target, 0) == 4)
        {
            Report(0, "M26 Visual painted");
            visualStage = 2;
        }
        if (visualStage == 2 && stage == 1)
        {
            ClearMaterialSlot(target, 0);
            Report(0, "M26 Visual cleared");
            visualStage = 3;
        }
        if (stage == 3)
        {
            return;
        }
        var status = SceneStatus(ticket);
        if (status == SceneLoadState.Loading)
        {
            return;
        }
        if (status != SceneLoadState.Ready)
        {
            Report(2, "M26 Request failed");
            stage = 3;
            return;
        }
        if (elapsed == 0f)
        {
            // 同じ Room を読み直しても旧世代を再利用しない。所属 Scene を省いた検索では解決させない
            var name = stage == 0 ? "Marker" : "Cube";
            var id = stage == 0 ? "00333000-3333-4033-a333-000003333001" : "9a00d731-7759-424c-9ade-fd086d624551";
            var loaded = FindByName(ticket, name);
            if (!IsAlive(loaded) || IsAlive(FindByName(name)) || !SameObject(FindById(ticket, id), loaded) ||
                !TryGetComponent<MeshRendererComponent>(loaded).Found || SameObject(previousInstance, loaded) ||
                IsAlive(previousInstance) || IsAlive(Resolve(ticket, target)))
            {
                throw new System.Exception("Scene or Prefab instance isolation");
            }
            // 失効した前世代と未装着を区別せず、未取得として扱える
            if (TryGetComponent<SplineComponent>(previousInstance).Found || TryGetComponent<SplineComponent>(Self()).Found)
            {
                throw new System.Exception("Stale spline");
            }
            var rail = GetComponent<SplineComponent>(loaded);
            if (stage == 0)
            {
                // Prefab の半分の Scale と平行移動を適用した Hermite の中点
                var middle = SampleSpline(loaded, rail.Length * 0.5);
                if (rail.IsClosed || rail.Length < 3.99999 || rail.Length > 4.00001 ||
                    middle.Position.X < 2.29999f || middle.Position.X > 2.30001f ||
                    middle.Position.Y < 1.49999f || middle.Position.Y > 1.50001f ||
                    middle.Position.Z != 0f || middle.Tangent.X < 0.99999f ||
                    middle.Tangent.Y < -0.00001f || middle.Tangent.Y > 0.00001f || middle.Tangent.Z != 0f)
                {
                    throw new System.Exception("Prefab spline sample");
                }
                Report(0, "Spline Prefab L=4 P=(2.3,1.5,0) T=(1,0,0)");
            }
            else
            {
                // 閉路を負の距離で参照し、Room を再読込しても同じ向きで取得できる
                var back = SampleSpline(loaded, -1.0);
                // 2/3 を float に丸めてから補間するので、Z は 1 単位に対して 1e-6 まで許容する
                if (!rail.IsClosed || rail.Length != 6.0 || back.Position.X != 0f || back.Position.Y != 0f ||
                    back.Position.Z < 0.999999f || back.Position.Z > 1.000001f ||
                    back.Tangent.X != 0f || back.Tangent.Y != 0f || back.Tangent.Z != -1f)
                {
                    throw new System.Exception("Scene spline sample");
                }
                var delta = ClampToInt((back.Position.Z - 1.0) * 1000000000.0, -1000, 1000);
                Report(0, "Spline Room L=6 P=(0,0,1) T=(0,0,-1) Z error (1e-9)=" + delta.ToString());
            }
            previousInstance = loaded;
            Report(0, stage == 0 ? "M26 Prefab ready" : "M26 Room ready");
        }
        if (stage != 0)
        {
            // 描画回数には依存せず、同じ時刻で経路の折り返しと復路を比較する
            var next = railTime + DeltaTime;
            var motion = TravelSpline(previousInstance, railTime, next, "Gate");
            // 経路を持つ Room 側は固定し、Start 側の親なし Cube を動かす。次の更新で実際の World 位置を照合する
            var follower = Resolve(target);
            if (railTime > 0.0)
            {
                var current = WorldPosition(follower);
                var expected = SampleSpline(previousInstance, motion.StartDistance);
                if (current.X != expected.Position.X || current.Y != expected.Position.Y || current.Z != expected.Position.Z)
                {
                    throw new System.Exception("Spline follower world position");
                }
            }
            SetPosition(follower, motion.Position);
            if (motion.MarkerCrossings == 1)
            {
                gateHits += 1;
            }
            if (railTime < 0.5 && next >= 0.5)
            {
                var corner = TravelSpline(previousInstance, railTime, 0.5);
                if (corner.Distance != 3.0 || corner.Position.Z != 3f || corner.Tangent.Z != -1f ||
                    !corner.Loop || corner.Duration != 1.5 || gateHits != 1)
                {
                    throw new System.Exception("Spline corner");
                }
                Report(0, "Spline 0.5s Z=3 Gate=1");
            }
            if (railTime < 1.0 && next >= 1.0)
            {
                var back = TravelSpline(previousInstance, railTime, 1.0);
                var laps = TravelSpline(previousInstance, 1.0, 4.0, "Gate");
                if (back.Distance != 4.5 || back.Position.Z != 1.5f || gateHits != 1 ||
                    laps.Loops != 2 || laps.MarkerCrossings != 2 || laps.Position.Z != back.Position.Z)
                {
                    throw new System.Exception("Spline return");
                }
                Report(0, "Spline 1.0s Z=1.5 Gate=1; 4.0s Z=1.5 Loops=2 Gate=2");
            }
            railTime = next;
        }
        elapsed += DeltaTime;
        if (elapsed < 1.25f)
        {
            return;
        }
        elapsed = 0f;
        railTime = 0.0;
        gateHits = 0;
        if (stage == 2)
        {
            // 二度目の Room は起動 Scene を破棄しても残る
            Report(0, "M26 Unload Start");
            stage = 3;
            UnloadCurrentScene();
            return;
        }
        Report(0, stage == 0 ? "M26 Unload Prefab" : "M26 Unload Room");
        UnloadScene(ticket);
        ticket = LoadScene(room);
        stage += 1;
    }

    protected override void OnDisable()
    {
        Report(0, "M26 Start disabled");
    }
}

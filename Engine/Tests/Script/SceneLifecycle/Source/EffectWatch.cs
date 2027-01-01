using Cue;

[Script("check.EffectWatch", "Effect watch", 1)]
public sealed class EffectWatch : Behaviour
{
    [Property("burst", "Burst")]
    private EffectRef burst;
    [Property("isRoom", "Is room")]
    private bool isRoom;
    private float elapsed;
    private int railTick;
    private int shakeId;

    protected override void Start()
    {
        if (isRoom)
        {
            SetMainCamera("RoomCamera");
        }
        Report(0, isRoom ? "M26 Room entered" : "M26 Prefab entered");
        ReplaceEffect(burst);
        CancelEffectChange();
        ReplaceEffect(burst);
    }

    protected override void Update()
    {
        elapsed += DeltaTime;
        if (isRoom)
        {
            // 同じ経路を再読込し、往路と復路の固定 Tick で視点とロールを数値化する
            railTick += 1;
            if (railTick == 15 || railTick == 45)
            {
                var center = ScreenPointToRay(new Float2(0.5f, 0.5f));
                var top = ScreenPointToRay(new Float2(0.5f, 0f));
                var z = ClampToInt(center.Origin.Z * 1000000.0, -10000000, 10000000);
                var dz = ClampToInt(center.Direction.Z * 1000000.0, -10000000, 10000000);
                var upX = ClampToInt(top.Direction.X * 1000000.0, -10000000, 10000000);
                var upY = ClampToInt(top.Direction.Y * 1000000.0, -10000000, 10000000);
                Report(0, "Rail tick=" + railTick.ToString() + " Z=" + z.ToString() + " DirZ=" + dz.ToString() +
                          " TopX=" + upX.ToString() + " TopY=" + upY.ToString());
                if (!center.IsValid || !top.IsValid || center.Origin.X != 0f || center.Origin.Y != 1f ||
                    upY < 433010 || upY > 433015 ||
                    (railTick == 15 && (z < 1874998 || z > 1875002 || dz < 999998 || upX < -250002 || upX > -249998)) ||
                    (railTick == 45 && (z < 2437498 || z > 2437502 || dz > -999998 || upX < 249998 || upX > 250002)))
                {
                    throw new System.Exception("Rail camera pose");
                }
            }
            // 復路を移動中のカメラから18 Tickで切り替える。存在しない名前の指定では遷移を妨げない
            if (railTick == 48)
            {
                SetMainCamera("BlendCamera", 0.3);
                TrySetMainCamera("Absent", 0.25);
            }
            // 追従中は自然終了、ブレンド中は途中で個別停止する。既存の 45・57 Tick で復帰も確認する
            if (railTick == 34 || railTick == 49)
            {
                shakeId = PlayCameraShake(new Float3(0.18f, 0.09f, 0f), new Float3(0f, 0f, 6f), 6.25,
                                          railTick == 34 ? 0.16 : 0.5, 1.0);
            }
            if (railTick == 57)
            {
                StopCameraShake(shakeId);
            }
            if ((railTick >= 34 && railTick <= 43) || (railTick >= 49 && railTick <= 56))
            {
                // Z=0 の目標へマーカーを重ね、マーカー中心の照準レイと同じ平面の交点を検査する
                var marker = WorldToScreenPoint(new Float3(0.2f, 1.1f, 0f));
                var ray = ScreenPointToRay(marker.Position);
                if (shakeId <= 0 || !marker.IsValid || !marker.IsInFrustum || !ray.IsValid || ray.Direction.Z >= 0f)
                {
                    throw new System.Exception("Shake camera marker");
                }
                var distance = -ray.Origin.Z / ray.Direction.Z;
                var hitX = ray.Origin.X + ray.Direction.X * distance;
                var hitY = ray.Origin.Y + ray.Direction.Y * distance;
                if (hitX < 0.19999f || hitX > 0.20001f || hitY < 1.09999f || hitY > 1.10001f ||
                    (railTick == 34 && (ray.Origin.X < 0.1558f || ray.Origin.X > 0.1560f)) ||
                    (railTick == 49 && (ray.Origin.X < 0.380f || ray.Origin.X > 0.382f)))
                {
                    throw new System.Exception("Shake camera hit");
                }
                UiRectOutline(marker.Position.X - 0.01f, marker.Position.Y - 0.01f, 0.02f, 0.02f,
                              new UIColor(1f, 0.8f, 0f, 1f), 2f, 1u);
                if (railTick == 34 || railTick == 49 || railTick == 53)
                {
                    var x = ClampToInt(ray.Origin.X * 1000000.0, -10000000, 10000000);
                    var y = ClampToInt(marker.Position.Y * 1000000.0, 0, 1000000);
                    Report(0, "Shake tick=" + railTick.ToString() + " X=" + x.ToString() +
                              " ScreenY=" + y.ToString() + " Hit=(0.2,1.1,0)");
                }
            }
            if (railTick == 48 || railTick == 57 || railTick == 66)
            {
                // どちらも -Z を向くため、画面上端中央の光線からロールに依存せず縦画角を確認できる
                var center = ScreenPointToRay(new Float2(0.5f, 0.5f));
                var top = ScreenPointToRay(new Float2(0.5f, 0f));
                var cosine = ClampToInt(-top.Direction.Z * 1000000.0, 0, 1000000);
                var x = ClampToInt(center.Origin.X * 1000000.0, -10000000, 10000000);
                var z = ClampToInt(center.Origin.Z * 1000000.0, -10000000, 10000000);
                Report(0, "Blend tick=" + railTick.ToString() + " CosHalfFov=" + cosine.ToString() +
                          " X=" + x.ToString() + " Z=" + z.ToString());
                if (!center.IsValid || !top.IsValid ||
                    (railTick == 48 && (cosine < 866020 || cosine > 866030 || x != 0 || z < 2324995 || z > 2325005)) ||
                    (railTick == 57 && (cosine < 793348 || cosine > 793358 || x < 1999995 || x > 2000005 ||
                                        z < 3162495 || z > 3162505)) ||
                    (railTick == 66 && (cosine < 707102 || cosine > 707112 || x != 4000000 || z != 4000000)))
                {
                    throw new System.Exception("Blend camera pose");
                }
            }
        }
        if (isRoom && elapsed > 4.0f)
        {
            Report(0, "M26 Unload final Room");
            UnloadCurrentScene();
        }
    }

    protected override void OnEffectEvent(EffectEvent reason)
    {
        if (reason == EffectEvent.Cancelled)
        {
            Report(0, "M26 Effect Cancelled");
        }
        if (reason == EffectEvent.Replaced)
        {
            Report(0, "M26 Effect Replaced");
        }
        if (reason == EffectEvent.Completed)
        {
            Report(0, "M26 Effect Completed");
            // 破棄時に別の終了理由を一度だけ受け取るため、再開後の再生時間は進めない
            PlayEffect();
            PauseEffect();
        }
        if (reason == EffectEvent.SceneDestroyed)
        {
            Report(0, "M26 Effect SceneDestroyed");
        }
        if (reason == EffectEvent.Failed)
        {
            Report(2, "M26 Effect Failed");
        }
    }

    protected override void OnDisable()
    {
        Report(0, isRoom ? "M26 Room exited" : "M26 Prefab exited");
    }
}

using Cue;

// 制作時に Scene と Asset が必要な API の型と C++ SDK への接続をビルドで確認する
[Script("test.EngineApiSurface", "Engine API Surface", 1)]
public sealed class EngineApiSurface : Behaviour
{
    private ObjectRef target;
    private SceneRequest scene;
    private ModelRef model;
    private MaterialRef material;
    private TableRef<ItemRow> items;
    private TableRef<ItemNameRow> names;
    private TableRef<EnemyRow> enemies;

    protected override void Update()
    {
        var obj = Resolve(target);
        if (!IsAlive(obj)) return;
        var position = WorldPosition(obj);
        var direction = new Float3(0f, 0f, 1f);
        var hit = Raycast(position, direction, 6f);
        if (hit.HasHit && IsAlive(hit.Object) && hit.Distance < 5f)
        {
            SetPosition(obj, hit.Position);
            AddImpulse(hit.Normal);
        }
        if (SphereCast(position, 1f, direction, 8f).HasHit ||
            CapsuleCast(position, 1f, 2f, direction, 8f).HasHit) AddForce(direction);
        var objects = OverlapBox(position, new Float3(1f, 2f, 3f));
        if (objects.Count > 0) SetScale(ObjectAt(objects, 0), direction);
        AddComponent<TransformComponent>(obj);
        var renderer = TryGetComponent<MeshRendererComponent>(obj);
        if (renderer.Found) Report(0u, renderer.Value.AssetId);
        if (SceneStatus(scene) == SceneLoadState.Ready)
        {
            var anchor = FindByName(scene, "Base");
            var player = Resolve(scene, target);
            if (IsAlive(anchor) && IsAlive(player)) SetParent(player, anchor);
            if (IsAlive(FindById(scene, "Marker"))) Report(0u, "found");
        }
        var data = PrefetchAsset(model);
        CancelAsset(data);
        ReleaseAsset(data);
        var request = RequestAsset(material);
        if (AssetStatus(request) == SceneLoadState.Ready) SetMaterial(obj, request);
        SetMaterialFloat(obj, 0, "SweepPosition", 0.75f);
        SetMaterialVector(obj, 0, "Offset", new Float2(0.1f, 0.2f));
        SetMaterialVector(obj, 0, "Direction", direction);
        SetMaterialVector(obj, 0, "Range", position, 0.5f);
        SetMaterialColor(obj, 0, "RGB", direction);
        SetMaterialColor(obj, 0, "GlowColor", direction, 1.0f);
        ClearMaterialParameter(obj, 0, "SweepPosition");
        ClearMaterial(obj);
        ReleaseAsset(request);
        if (HasRow(items, "sword") && HasRow(enemies, "wolf"))
        {
            var sword = GetRow(items, "sword");
            var wolf = GetRow(enemies, "wolf");
            if (wolf.Hp > 0 && wolf.AttackIntervalMs > 0 && sword.Attack > wolf.Attack && sword.Price > 0 &&
                HasRow(names, sword.NameKey))
            {
                var title = GetRow(names, sword.NameKey);
                Label(0f, 0f, 1f, 1f, title.Ja + title.En + wolf.NameKey);
            }
        }
        PlayAnimation(0);
        PlayAnimation(1, 0f, 1f, 0.25f, true);
        SetAnimationPlaying(true);
        SeekAnimation(0.5f);
        SeekEffect(0.25);
        SetEffectSeed(33u);
        SetEffectSpeed(1.25f);
        SetEffectParameter("Glow", 0.5f);
        ClearEffectParameter("Glow");
        SetDisplay(DisplayWidth(), DisplayHeight(), MaxFps(), VSync());
    }
}

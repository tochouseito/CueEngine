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

    protected override void Start()
    {
        SetMainCamera();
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
            previousInstance = loaded;
            Report(0, stage == 0 ? "M26 Prefab ready" : "M26 Room ready");
        }
        elapsed += DeltaTime;
        if (elapsed < 1.25f)
        {
            return;
        }
        elapsed = 0f;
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

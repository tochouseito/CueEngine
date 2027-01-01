using Cue;

[Script("test.Workflow", "Prefab workflow", 1)]
public sealed class Workflow : Behaviour
{
    [Property("formation", "Formation")]
    private PrefabRef formation;
    [Property("stage", "Stage")]
    private SceneRef stage;
    [Property("placed", "Placed")]
    private ObjectRef placed;
    private ObjectPool pool;
    private SceneRequest spawned;
    private SceneRequest loaded;
    private GameObject first;
    private GameObject reused;
    private int step;
    private int height;

    protected override void Start()
    {
        SetMainCamera();
        spawned = SpawnPrefab(formation);
        loaded = LoadScene(stage);
        pool = PreparePool(formation, 1, 0, 1);
    }

    protected override void Update()
    {
        if (step == 5) return;
        if (step == 0)
        {
            if (SceneStatus(spawned) == SceneLoadState.Loading || SceneStatus(loaded) == SceneLoadState.Loading ||
                PoolStatus(pool) == SceneLoadState.Loading) return;
            if (SceneStatus(spawned) != SceneLoadState.Ready || SceneStatus(loaded) != SceneLoadState.Ready ||
                PoolStatus(pool) != SceneLoadState.Ready) throw new System.Exception("Prefab load failed");
            first = TryAcquire(pool);
            if (!IsAlive(first)) return;
            SetPosition(first, new Float3(4f, 0f, 0f));
            step = 1;
            return;
        }
        // 貸出の次の更新で Script が有効になり、World 座標が確定する
        if (step == 1)
        {
            var original = GetScript<Formation>(Resolve(placed));
            var other = GetScript<Formation>(FindByName(loaded, "Formation"));
            var spawnedGroup = GetScript<Formation>(FindByName(spawned, "Formation"));
            var pooled = GetScript<Formation>(first);
            if (original == null || other == null || spawnedGroup == null || pooled == null)
                throw new System.Exception("Missing formation");
            height = original.Check(-4);
            if (other.Check(-8) != height || spawnedGroup.Check(0) != height || pooled.Check(4) != height)
                throw new System.Exception("Scene and pool differ");
            Report(0, "Workflow|placed+loaded+spawned+pool");
            if (!ReturnToPool(first) || IsAlive(first)) throw new System.Exception("Stale lease");
            step = 2;
            return;
        }
        if (step == 2)
        {
            reused = TryAcquire(pool);
            if (!IsAlive(reused)) return;
            if (IsAlive(first) || SameObject(first, reused) || GetPoolInfo(pool).Capacity != 1 ||
                WorldPosition(reused).X != 0f) throw new System.Exception("Pool reset failed");
            SetPosition(reused, new Float3(8f, 0f, 0f));
            step = 3;
            return;
        }
        if (step == 3)
        {
            step = 4;
            return;
        }
        var group = GetScript<Formation>(reused);
        if (group == null || group.Check(8) != height) throw new System.Exception("Pool reuse mismatch");
        // 全経路が一致して初めて起動配置を動かす。製品 App は最終描画行列から結果を読み取れる
        SetPosition(Resolve(placed), new Float3(-4f, height, 0f));
        if (height == 1) Report(0, "Workflow|reused|1");
        else Report(0, "Workflow|reused|2");
        step = 5;
    }
}

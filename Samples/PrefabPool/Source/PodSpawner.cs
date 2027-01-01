using Cue;

[Script("sample.PodSpawner", "Prefab Pool", 1)]
public sealed class PodSpawner : Behaviour
{
    // Inspector で選ぶ永続設定。実行中の貸出やチケットは保存しない
    [Property("pod", "Prefab")]
    private PrefabRef pod;
    [Property("initial", "Initial capacity", 0, 1024)]
    private int initial = 2;
    [Property("growth", "Growth", 0, 1024)]
    private int growth = 2;
    [Property("maximum", "Max capacity", 1, 1024)]
    private int maximum = 4;

    private ObjectPool pool;
    private GameObject left;
    private GameObject right;
    private int phase;
    private int frames;

    protected override void Start()
    {
        SetMainCamera();
        // この例では最低二つ並べる。固定容量は初期数と上限を揃え、増設数を 0 にする
        if (maximum < 2 || initial > maximum || (initial < maximum && growth == 0))
        {
            throw new System.Exception("Invalid pod pool settings");
        }
        pool = PreparePool(pod, initial, growth, maximum);
    }

    protected override void Update()
    {
        if (phase == 3 || PoolStatus(pool) == SceneLoadState.Loading)
        {
            return;
        }
        if (PoolStatus(pool) != SceneLoadState.Ready)
        {
            throw new System.Exception("Pod preparation failed");
        }
        if (phase == 0)
        {
            left = TryAcquire(pool);
            if (!IsAlive(left))
            {
                return;
            }
            SetPosition(left, new Float3(-1f, 0f, 0f));
            phase = 1;
        }
        if (phase == 1)
        {
            // 空きがない場合は次の更新境界で増設される
            right = TryAcquire(pool);
            if (!IsAlive(right))
            {
                return;
            }
            SetPosition(right, new Float3(1f, 0f, 0f));
            var info = GetPoolInfo(pool);
            if (info.InUse != 2 || info.MaxCapacity != maximum || SameObject(left, right))
            {
                throw new System.Exception("Pod identity mismatch");
            }
            if (info.Capacity == info.MaxCapacity && info.Available == 0)
            {
                if (IsAlive(TryAcquire(pool)))
                {
                    throw new System.Exception("Unexpected third pod");
                }
                Report(0, "Pool exhausted");
            }
            frames = frames + 1;
            phase = 2;
            return;
        }
        if (frames < 30)
        {
            frames = frames + 1;
            return;
        }
        if (frames == 30)
        {
            // 返却直後は古い参照を使えず、同一フレームで二度返すこともできない
            if (!ReturnToPool(left) || IsAlive(left) || ReturnToPool(left) || GetPoolInfo(pool).Pending != 1)
            {
                throw new System.Exception("Pod return mismatch");
            }
            Report(0, "Pool expired");
            frames = frames + 1;
            return;
        }
        var reused = TryAcquire(pool);
        if (!IsAlive(reused) || IsAlive(left) || SameObject(left, reused) ||
            WorldPosition(reused).X != 0f || WorldPosition(right).X != 1f)
        {
            throw new System.Exception("Pod reuse mismatch");
        }
        SetPosition(reused, new Float3(-1f, 1f, 0f));
        Report(0, "Pool reused");
        phase = 3;
    }
}

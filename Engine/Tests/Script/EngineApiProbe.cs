using Cue;

[Script("test.EngineApiProbe", "Engine API", 1)]
public sealed class EngineApiProbe : Behaviour
{
    private int step;
    private GameObject child;

    protected override void Update()
    {
        if (step == 0)
        {
            if (IsAlive(FindByName("Missing")) || !SameObject(FindByName("Hero"), Self()))
                throw new System.Exception("lookup");
            CreateObject("f80c345d-a697-4e11-9490-3b3923b926c0", "Hero");
            if (IsAlive(FindById("f80c345d-a697-4e11-9490-3b3923b926c0")))
                throw new System.Exception("published too early");
            if (HasSave(1u)) throw new System.Exception("save domain");
            if (!SaveText(1u, "ダンジョン")) throw new System.Exception("save publication");
            var bytes = AppendInt(AppendByte(EmptySave(), 2), -500);
            var outcome = SaveBytesWithResult(3u, AppendFloat(bytes, 0.75f));
            if (!outcome.Published) throw new System.Exception("binary publication");
            if (outcome.DurabilityConfirmed) Report(0u, "durable");
            if (UiLine("刀剣", 5) != "..." || UiLine("剣\n弓", 7) != "剣 弓" ||
                ClampToInt(3.25, 0, 10).ToString() != "3" || SceneById("scene").Id != "scene")
                throw new System.Exception("display values");
            if (bytes.Length != 5) throw new System.Exception("save value semantics");
            SetDisplay(1280u, 720u, 75u, true);
        }
        if (step == 1)
        {
            child = FindById("f80c345d-a697-4e11-9490-3b3923b926c0");
            if (!IsAlive(child) || IsAlive(FindByName("Hero")) || TryGetComponent<CameraComponent>(child).Found)
                throw new System.Exception("ambiguous or missing");
            SetPosition(child, new Float3(1f, 2f, 3f));
            SetParent(child, Self());
            AddComponent<CameraComponent>(child);
            AddComponent<MeshRendererComponent>(child);
            if (TryGetComponent<MeshRendererComponent>(child).Found || IsAlive(GetParent(child)))
                throw new System.Exception("changes leaked during callback");
            var slots = ListSaveSlots();
            var saved = LoadBytes(3u);
            if (slots.Count != 2 || SlotAt(slots, 0) != 1u || SlotAt(slots, 1) != 3u ||
                LoadText(1u) != "ダンジョン" || saved.Length != 9 || ReadByte(saved, 0) != 2 ||
                ReadInt(saved, 1) != -500 || ReadFloat(saved, 5) != 0.75f || !RemoveSave(3u) || RemoveSave(3u))
                throw new System.Exception("save round trip");
        }
        if (step == 2)
        {
            var camera = TryGetComponent<CameraComponent>(child);
            if (!camera.Found || camera.Value.NearClip <= 0f || !SameObject(GetParent(child), Self()) ||
                GetComponent<TransformComponent>(child).Position.X != 1f || WorldPosition(child).X != 11f)
                throw new System.Exception("hierarchy or components");
            SetCamera(child, 1.2f, 0.2f, 100f);
            SetMainCamera(child);
            if (!SameObject(GetMainCamera(), child) || GetComponent<CameraComponent>(child).NearClip != 0.2f)
                throw new System.Exception("camera");
            ClearMainCamera();
            SetBaseColor(child, new Float3(1f, 0.5f, 0f), 1f);
            ClearBaseColor(child);
            RemoveComponent<CameraComponent>(child);
            RemoveComponent<MeshRendererComponent>(child);
            ClearParent(child);
            SetActive(child, false);
            if (IsActive(child) || !TryGetComponent<CameraComponent>(child).Found)
                throw new System.Exception("inactive or removed early");
        }
        if (step == 3)
        {
            if (IsAlive(GetParent(child)) || TryGetComponent<CameraComponent>(child).Found ||
                TryGetComponent<MeshRendererComponent>(child).Found)
                throw new System.Exception("component removal");
            SetActive(child, true);
            AddComponent<CameraComponent>(child);
            Destroy(child);
            if (IsAlive(child) || TryGetComponent<TransformComponent>(child).Found)
                throw new System.Exception("retiring entity");
            CreateObject("f80c345d-a697-4e11-9490-3b3923b926c0", "Fresh");
        }
        if (step == 4)
        {
            var replacement = FindByName("Fresh");
            if (IsAlive(child) || !IsAlive(replacement) || SameObject(child, replacement) ||
                TryGetComponent<CameraComponent>(replacement).Found || MaxFps() != 75u || !VSync() ||
                DeltaNanoseconds() <= 0L || UpdateTick() == 0UL)
                throw new System.Exception("generation or time");
            Report(0u, "engine-api-ok");
        }
        step += 1;
    }
}

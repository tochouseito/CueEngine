namespace Cue
{
    // 実行時の世代付き Handle と取得時点の値。Scene の Property には保存しない
    public struct GameObject {}
    public struct ObjectPool {}
    public enum TimelineAction { Trigger, Enter, Leave, Restore }
    public enum TimelineEventKind { Signal, SpawnPrefab, Camera, Audio, Effect }
    // 同じ Scene の演出が通過した境界。割り当てがない場合の TargetId は空文字列
    public struct TimelineEvent
    {
        public string TimelineId { get; }
        public string EventId { get; }
        public string TrackId { get; }
        public string TargetId { get; }
        public string Name { get; }
        public double Position { get; }
        public TimelineAction Action { get; }
        public TimelineEventKind Kind { get; }
    }
    // 取得時点のスナップショット。Position と Length は秒または World 距離
    public struct TimelineInfo
    {
        public double Position { get; }
        public double Length { get; }
        public double Speed { get; }
        public bool IsPlaying { get; }
        public bool IsPaused { get; }
        public bool IsFinished { get; }
        public bool Loop { get; }
        public bool IsDistance { get; }
        public int TriggerCount { get; }
        public int ActiveCount { get; }
    }
    public struct PoolInfo
    {
        public int Capacity { get; }
        public int Available { get; }
        public int InUse { get; }
        public int Pending { get; }
        public int MaxCapacity { get; }
    }
    public partial struct SceneRef
    {
        public string Id { get; }
    }
    public partial struct AudioRef
    {
        public string Id { get; }
    }
    public struct TransformComponent
    {
        public Float3 Position { get; }
        public Float3 Scale { get; }
    }
    // 最後に同期した World 空間の経路。配置や Scale の変更後は再取得する
    public struct SplineComponent
    {
        public double Length { get; }
        public bool IsClosed { get; }
    }
    public struct SplineSample
    {
        public Float3 Position { get; }
        public Float3 Tangent { get; }
    }
    public struct SplineTravel
    {
        public Float3 Position { get; }
        public Float3 Tangent { get; }
        public double StartDistance { get; }
        public double Distance { get; }
        public double Length { get; }
        public double Duration { get; }
        public ulong Loops { get; }
        public ulong MarkerCrossings { get; }
        public bool IsFinished { get; }
        public bool Loop { get; }
    }
    // ゲームのメインカメラから出る World 空間のレイ
    public struct CameraRay
    {
        public Float3 Origin { get; }
        public Float3 Direction { get; }
        public bool IsValid { get; }
    }
    // Position は Input.Pointer() と同じ左上原点の正規化座標
    public struct ScreenPoint
    {
        public Float2 Position { get; }
        public float Depth { get; }
        public bool IsValid { get; }
        public bool IsInFrustum { get; }
    }
    public struct CameraComponent
    {
        public float VerticalFovRadians { get; }
        public float NearClip { get; }
        public float FarClip { get; }
    }
    public struct MeshRendererComponent
    {
        public string AssetId { get; }
    }
    public struct ComponentResult<T> where T : struct
    {
        public bool Found { get; }
        public T Value { get; }
    }
    public struct RaycastHit
    {
        public bool HasHit { get; }
        public GameObject Object { get; }
        public Float3 Position { get; }
        public Float3 Normal { get; }
        public float Distance { get; }
    }
    public struct AssetRequest {}
    public struct SaveSlots
    {
        public int Count { get; }
    }
    public struct SaveData
    {
        public int Length { get; }
    }
    public struct SaveOutcome
    {
        public bool Published { get; }
        public bool DurabilityConfirmed { get; }
    }
    public struct ObjectList
    {
        public int Count { get; }
    }
    public partial struct ItemRow
    {
        public string NameKey { get; }
        public int Attack { get; }
        public int Price { get; }
    }
    public partial struct ItemNameRow
    {
        public string Ja { get; }
        public string En { get; }
    }
    public partial struct EnemyRow
    {
        public string NameKey { get; }
        public int Hp { get; }
        public int Attack { get; }
        public int AttackIntervalMs { get; }
    }

    public abstract partial class Behaviour
    {
        protected SceneRef SceneById(string id) => default;
        protected int ClampToInt(double value, int minimum, int maximum) => default;
        protected string UiLine(string text, int maxUtf8Bytes) => default;
        protected void RequireObject(ObjectRef target) {}
        protected GameObject Self() => default;
        protected GameObject Resolve(ObjectRef target) => default;
        protected GameObject Resolve(SceneRequest scene, ObjectRef target) => default;
        protected GameObject FindByName(string name) => default;
        protected GameObject FindByName(SceneRequest scene, string name) => default;
        protected GameObject FindById(string id) => default;
        protected GameObject FindById(SceneRequest scene, string id) => default;
        protected bool SameObject(GameObject a, GameObject b) => default;
        protected bool IsAlive(GameObject target) => default;
        protected ObjectPool PreparePool(PrefabRef prefab, int initialCapacity, int growth, int maxCapacity) => default;
        protected SceneLoadState PoolStatus(ObjectPool pool) => default;
        protected PoolInfo GetPoolInfo(ObjectPool pool) => default;
        protected GameObject TryAcquire(ObjectPool pool) => default;
        protected bool ReturnToPool(GameObject target) => default;
        protected void DisposePool(ObjectPool pool) {}
        protected virtual void OnTimelineEvent(TimelineEvent notice) {}
        protected TimelineInfo GetTimelineInfo(string id) => default;
        protected void PlayTimeline(string id) {}
        protected void PlayTimeline(string id, bool loop, double speed) {}
        protected void PauseTimeline(string id) {}
        protected void ResumeTimeline(string id) {}
        protected void StopTimeline(string id) {}
        protected void SeekTimeline(string id, double position) {}
        protected void SetTimelineSpeed(string id, double speed) {}
        protected void AdvanceTimelineDistance(string id, double distance) {}
        protected bool IsActive(GameObject target) => default;
        protected void SetActive(GameObject target, bool active) {}
        protected void CreateObject(string id, string name) {}
        protected void Destroy(GameObject target) {}
        protected GameObject GetParent(GameObject target) => default;
        protected void SetParent(GameObject target, GameObject parent) {}
        protected void ClearParent(GameObject target) {}
        protected Float3 WorldPosition(GameObject target) => default;
        protected SplineSample SampleSpline(GameObject target, double distance) => default;
        protected SplineTravel TravelSpline(GameObject target, double fromSeconds, double toSeconds) => default;
        protected SplineTravel TravelSpline(GameObject target, double fromSeconds, double toSeconds, string marker) => default;
        protected void SetPosition(GameObject target, Float3 position) {}
        protected void SetScale(GameObject target, Float3 scale) {}
        protected T GetComponent<T>(GameObject target) where T : struct => default;
        protected ComponentResult<T> TryGetComponent<T>(GameObject target) where T : struct => default;
        protected void AddComponent<T>(GameObject target) where T : struct {}
        protected void RemoveComponent<T>(GameObject target) where T : struct {}

        protected GameObject GetMainCamera() => default;
        protected CameraRay ScreenPointToRay(Float2 position) => default;
        protected ScreenPoint WorldToScreenPoint(Float3 position) => default;
        protected void SetMainCamera(GameObject target) {}
        protected void SetMainCamera(GameObject target, double blendSeconds) {}
        protected void ClearMainCamera() {}
        protected int PlayCameraShake(Float3 translation, Float3 rotationDegrees, double frequencyHz, double durationSeconds) => default;
        protected int PlayCameraShake(Float3 translation, Float3 rotationDegrees, double frequencyHz, double durationSeconds, double decay) => default;
        protected void StopCameraShake(int id) {}
        protected void StopAllCameraShakes() {}
        protected void SetCamera(GameObject target, float verticalFovRadians, float nearClip, float farClip) {}
        protected void SetBaseColor(GameObject target, Float3 color, float alpha) {}
        protected void ClearBaseColor(GameObject target) {}
        protected void SetMaterialFloat(GameObject target, int slot, string name, float value) {}
        protected void SetMaterialVector(GameObject target, int slot, string name, Float2 value) {}
        protected void SetMaterialVector(GameObject target, int slot, string name, Float3 value) {}
        protected void SetMaterialVector(GameObject target, int slot, string name, Float3 xyz, float w) {}
        protected void SetMaterialColor(GameObject target, int slot, string name, Float3 rgb) {}
        protected void SetMaterialColor(GameObject target, int slot, string name, Float3 rgb, float alpha) {}
        protected void ClearMaterialParameter(GameObject target, int slot, string name) {}
        protected void AddForce(Float3 force) {}
        protected void AddImpulse(Float3 impulse) {}
        protected RaycastHit Raycast(Float3 origin, Float3 direction, float distance, bool triggers = false) => default;
        protected RaycastHit SphereCast(Float3 origin, float radius, Float3 direction, float distance) => default;
        protected RaycastHit CapsuleCast(Float3 origin, float radius, float halfHeight, Float3 direction, float distance) => default;
        protected ObjectList OverlapBox(Float3 center, Float3 halfExtents) => default;
        protected GameObject ObjectAt(ObjectList objects, int index) => default;
        protected void PlayAnimation(int clip) {}
        protected void PlayAnimation(int clip, float start, float speed, float transition, bool loop) {}
        protected void SetAnimationPlaying(bool playing) {}
        protected void SeekAnimation(float seconds) {}
        protected void SeekEffect(double seconds) {}
        protected void SetEffectSpeed(float speed) {}
        protected void SetEffectSeed(uint seed) {}
        protected void SetEffectParameter(string name, float value) {}
        protected void ClearEffectParameter(string name) {}
        protected AssetRequest RequestAsset(ModelRef model) => default;
        protected AssetRequest RequestAsset(MaterialRef material) => default;
        protected AssetRequest PrefetchAsset(ModelRef model) => default;
        protected AssetRequest PrefetchAsset(MaterialRef material) => default;
        protected SceneLoadState AssetStatus(AssetRequest request) => default;
        protected void CancelAsset(AssetRequest request) {}
        protected void ReleaseAsset(AssetRequest request) {}
        protected void SetMaterial(GameObject target, AssetRequest material) {}
        protected void ClearMaterial(GameObject target) {}
        protected ItemRow GetRow(TableRef<ItemRow> table, string key) => default;
        protected EnemyRow GetRow(TableRef<EnemyRow> table, string key) => default;
        protected ItemNameRow GetRow(TableRef<ItemNameRow> table, string key) => default;
        protected bool HasRow(TableRef<ItemRow> table, string key) => default;
        protected bool HasRow(TableRef<EnemyRow> table, string key) => default;
        protected bool HasRow(TableRef<ItemNameRow> table, string key) => default;
        protected bool HasSave(uint slot) => default;
        protected SaveSlots ListSaveSlots() => default;
        protected uint SlotAt(SaveSlots slots, int index) => default;
        protected SaveData EmptySave() => default;
        protected SaveData AppendInt(SaveData data, int value) => default;
        protected SaveData AppendFloat(SaveData data, float value) => default;
        protected SaveData AppendByte(SaveData data, int value) => default;
        protected int ReadInt(SaveData data, int offset) => default;
        protected float ReadFloat(SaveData data, int offset) => default;
        protected int ReadByte(SaveData data, int offset) => default;
        protected SaveData LoadBytes(uint slot) => default;
        protected bool SaveBytes(uint slot, SaveData data) => default;
        protected bool SaveText(uint slot, string text) => default;
        protected SaveOutcome SaveBytesWithResult(uint slot, SaveData data) => default;
        protected SaveOutcome SaveTextWithResult(uint slot, string text) => default;
        protected string LoadText(uint slot) => default;
        protected bool RemoveSave(uint slot) => default;
        protected uint DisplayWidth() => default;
        protected uint DisplayHeight() => default;
        protected uint MaxFps() => default;
        protected bool VSync() => default;
        protected void SetDisplay(uint width, uint height, uint maxFps, bool vsync) {}
        protected ulong UpdateTick() => default;
        protected long DeltaNanoseconds() => default;
    }
}

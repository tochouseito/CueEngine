// ゲームコードの型検査用。Roslyn に宣言だけを読み込ませ、製品には同梱しない
using System;

namespace Cue
{
    [AttributeUsage(AttributeTargets.Class)]
    public sealed class ScriptAttribute : Attribute
    {
        public ScriptAttribute(string id, string label, uint schema) {}
    }

    // ゲーム固有のネイティブ処理を 1 つの Behaviour に閉じ込める
    [AttributeUsage(AttributeTargets.Class)]
    public sealed class NativeBaseAttribute : Attribute
    {
        public NativeBaseAttribute(string header, string qualifiedType) {}
    }

    [AttributeUsage(AttributeTargets.Method)]
    public sealed class NativeCallAttribute : Attribute
    {
        public NativeCallAttribute(string method) {}
    }

    [AttributeUsage(AttributeTargets.Field)]
    public sealed class PropertyAttribute : Attribute
    {
        public PropertyAttribute(string id, string label) {}
        public PropertyAttribute(string id, string label, double minimum, double maximum) {}
        public string Heading { get; set; }
        public string Description { get; set; }
        public string Formerly { get; set; }
        public bool ReadOnly { get; set; }
        public bool Hidden { get; set; }
    }

    [AttributeUsage(AttributeTargets.Field)]
    public sealed class OptionAttribute : Attribute
    {
        public OptionAttribute(string id, string label) {}
    }

    // 保存先は Scene の Object ID。実行時の Entity 参照を保持しない
    public struct ObjectRef {}
    public partial struct AudioRef {}
    public struct EffectRef {}
    public struct ModelRef {}
    public struct MaterialRef {}
    public struct TextureRef {}
    public partial struct SceneRef {}
    public struct PrefabRef {}
    // 要求は World 内の寿命を持つ。Scene の保存データには含めない
    public struct SceneRequest {}
    public enum SceneLoadState { Loading, Ready, Failed, Cancelled }
    public partial struct ItemRow {}
    public partial struct ItemNameRow {}
    public partial struct EnemyRow {}
    public struct TableRef<Row> where Row : struct {}

    // 同じ Behaviour 内で共有できる参照。コールバックを越えて残す参照はフィールドに保持する
    public sealed class State
    {
        public State(double value = 0.0) { Value = value; }
        public double Value;
        public State Next, Other;
    }

    // RGBA と部品用の設定は値として提出し、更新後に Script の領域を参照しない
    public readonly struct UIColor
    {
        public UIColor(float r, float g, float b, float a = 1) {}
    }

    public readonly struct UIStyle
    {
        public UIStyle(UIColor background, UIColor text, UIColor border, UIColor fill,
                       float borderWidth = 0, float radius = 0, float padding = 8, float opacity = 1) {}
    }

    public partial struct Float2
    {
        public float X, Y;
        public Float2(float x, float y) { X = x; Y = y; }
    }

    public partial struct Float3
    {
        public float X, Y, Z;
        public Float3(float x, float y, float z) { X = x; Y = y; Z = z; }
    }

    public sealed partial class LocalTransform
    {
        private LocalTransform() {}
        public Float3 Position, Scale, Rotate;
        public void Translate(float x, float y = 0f, float z = 0f) {}
        public void Translate(Float3 translation) {}
    }

    public enum GameKey
    {
        A, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
        Digit0, Digit1, Digit2, Digit3, Digit4, Digit5, Digit6, Digit7, Digit8, Digit9,
        Space, Enter, Tab, Escape, Backspace, Left, Right, Up, Down, Insert, Delete, Home, End, PageUp, PageDown,
        LeftShift, RightShift, LeftControl, RightControl, LeftAlt, RightAlt, LeftSuper, RightSuper,
        CapsLock, NumLock, ScrollLock, PrintScreen, Pause,
        F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12, F13, F14, F15, F16, F17, F18, F19, F20, F21, F22, F23, F24,
        Numpad0, Numpad1, Numpad2, Numpad3, Numpad4, Numpad5, Numpad6, Numpad7, Numpad8, Numpad9,
        NumpadAdd, NumpadSubtract, NumpadMultiply, NumpadDivide, NumpadDecimal, NumpadEnter,
        Semicolon, Equal, Comma, Minus, Period, Slash, Grave, LeftBracket, Backslash, RightBracket, Apostrophe
    }

    public enum MouseButton { Left, Right, Middle, X1, X2 }
    public enum EffectEvent { Completed = 1, Stopped, Replaced, SceneDestroyed, Cancelled, Failed, Restarted }

    public static class Input
    {
        public static bool IsDown(GameKey key) => default;
        public static bool WasPressed(GameKey key) => default;
        public static bool WasReleased(GameKey key) => default;
        public static bool IsDown(MouseButton button) => default;
        public static bool WasPressed(MouseButton button) => default;
        public static bool WasReleased(MouseButton button) => default;
        public static Float2 Vector(string action) => default;
        public static float Axis(string action) => default;
        public static bool ButtonDown(string action) => default;
        public static bool ButtonPressed(string action) => default;
        public static bool ButtonReleased(string action) => default;
        public static bool HasPointer() => default;
        public static bool HasPointerPress() => default;
        public static bool WasReset() => default;
        public static Float2 Pointer() => default;
        public static Float2 PointerPress() => default;
        public static bool Rebind(string action, uint slot, GameKey key) => default;
        public static bool Rebind(string action, uint slot, MouseButton button) => default;
        public static bool LoadBindings(uint player) => default;
        public static bool SaveBindings(uint player) => default;
        public static bool ResetBindings(uint player) => default;
    }

    public struct Collision
    {
        public bool IsTrigger { get; }
    }

    public abstract partial class Behaviour
    {
        protected float DeltaTime => default;
        protected ulong StateCount => default;
        protected LocalTransform Transform => default;
        protected void SetMainCamera() {}
        protected void SetMainCamera(double blendSeconds) {}
        protected void SetMainCamera(string name) {}
        protected void SetMainCamera(string name, double blendSeconds) {}
        protected void TrySetMainCamera(string name) {}
        protected void TrySetMainCamera(string name, double blendSeconds) {}
        protected SceneRequest LoadScene(SceneRef scene) => default;
        protected SceneRequest SpawnPrefab(PrefabRef prefab) => default;
        protected SceneLoadState SceneStatus(SceneRequest request) => default;
        protected void CancelSceneLoad(SceneRequest request) {}
        protected void UnloadScene(SceneRequest request) {}
        protected void UnloadCurrentScene() {}
        protected void PlaySound(AudioRef clip, float volume = 1.0f) {}
        protected void PlayEffect() {}
        protected void StopEffect() {}
        protected void PauseEffect() {}
        protected void ResumeEffect() {}
        protected void ReplaceEffect(EffectRef asset) {}
        protected void CancelEffectChange() {}
        protected virtual void OnEffectEvent(EffectEvent reason) {}
        protected void PlayAudioSource() {}
        protected void StopAudioSource() {}
        protected void SetAudioSourceVolume(float volume) {}
        protected void SetAnimationSpeed(float metresPerSecond) {}
        protected void SetAnimationFloat(string name, float value) {}
        protected void SetAnimationInt(string name, int value) {}
        protected void SetAnimationBool(string name, bool value) {}
        protected void SetAnimationTrigger(string name) {}
        protected void ResetAnimationTrigger(string name) {}
        protected void SetMasterVolume(float volume) {}
        protected void SetBgmVolume(float volume) {}
        protected void SetSfxVolume(float volume) {}
        protected void NavigateTo(float x, float y, float z) {}
        protected void StopNavigation() {}
        protected int NavigationStatus() => default;
        protected bool HasArrived() => default;
        protected bool IsUnreachable() => default;
        protected bool Exists(ObjectRef target) => default;
        protected bool IsOther(Collision collision, ObjectRef expected) => default;
        protected void Label(float x, float y, float width, float height, string text) {}
        protected bool Button(float x, float y, float width, float height, string text) => default;
        protected void Bar(float x, float y, float width, float height, float fraction) {}
        protected void Label(float x, float y, float width, float height, string text, UIStyle style) {}
        protected bool Button(float x, float y, float width, float height, string text, UIStyle style) => default;
        protected void Bar(float x, float y, float width, float height, float fraction, UIStyle style) {}
        protected void UiRect(float x, float y, float width, float height, UIColor color, uint layer = 0) {}
        protected void UiRectOutline(float x, float y, float width, float height, UIColor color, float thickness, uint layer = 0) {}
        protected void UiDrawLine(Float2 start, Float2 end, UIColor color, float thickness, uint layer = 0) {}
        protected void UiPolygon(Float2[] points, UIColor color, float thickness = 0, uint layer = 0) {}
        protected void UiImage(float x, float y, float width, float height, TextureRef texture) {}
        protected void UiImage(float x, float y, float width, float height, TextureRef texture, UIColor color,
                               float degrees = 0) {}
        protected void UiImage(float x, float y, float width, float height, TextureRef texture, UIColor color,
                               float degrees, Float2 pivot, uint layer = 0) {}
        protected void UiNineSlice(float x, float y, float width, float height, TextureRef texture,
                                   float left, float top, float right, float bottom) {}
        protected void UiNineSlice(float x, float y, float width, float height, TextureRef texture,
                                   float left, float top, float right, float bottom, UIColor color, uint layer = 0) {}
        protected float UiValue(ObjectRef target) => default;
        protected bool UiPressed(ObjectRef target) => default;
        // 光源の向きと位置は Transform から得る。半角は度、色は線形 RGB
        protected void SetPointLight(ObjectRef target, Float3 color, float intensity, float range) {}
        protected void SetDirectionalLight(ObjectRef target, Float3 color, float intensity) {}
        protected void SetSpotLight(ObjectRef target, Float3 color, float intensity, float range, float inner, float outer) {}
        protected void SetLine(ObjectRef target, Float3 start, Float3 end, Float3 color, float alpha) {}
        // 1 読込、2 CPU 準備完了、3 転送待ち、4 描画データ反映、5 失敗、6 取消
        protected int ReplaceModel(ObjectRef target, ModelRef model) => default;
        protected int ModelStatus(ObjectRef target) => default;
        protected int CancelModelChange(ObjectRef target) => default;
        protected int SetMaterialSlot(ObjectRef target, int slot, MaterialRef material) => default;
        protected int ClearMaterialSlot(ObjectRef target, int slot) => default;
        protected int MaterialSlotStatus(ObjectRef target, int slot) => default;
        protected int CancelMaterialSlotChange(ObjectRef target, int slot) => default;
        protected void SetUiValue(ObjectRef target, float value) {}
        protected void SetUiText(ObjectRef target, string text) {}
        protected void Report(uint severity, string message) {}
        protected virtual void Awake() {}
        protected virtual void Start() {}
        protected virtual void OnEnable() {}
        protected virtual void OnDisable() {}
        protected virtual void OnCollisionEnter(Collision collision) {}
        protected virtual void OnCollisionStay(Collision collision) {}
        protected virtual void OnCollisionExit(Collision collision) {}
        protected virtual void OnTriggerEnter(Collision collision) {}
        protected virtual void OnTriggerStay(Collision collision) {}
        protected virtual void OnTriggerExit(Collision collision) {}
        protected virtual void OnApplicationPause(bool paused) {}
        protected virtual void OnApplicationFocus(bool focused) {}
        protected virtual void FixedUpdate() {}
        protected virtual void Update() {}
        protected virtual void LateUpdate() {}
        protected virtual void OnDestroy() {}
    }
}

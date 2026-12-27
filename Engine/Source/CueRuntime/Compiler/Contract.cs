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
    }

    [AttributeUsage(AttributeTargets.Field)]
    public sealed class OptionAttribute : Attribute
    {
        public OptionAttribute(string id, string label) {}
    }

    // 保存先は Scene の Object ID。実行時の Entity 参照を保持しない
    public struct ObjectRef {}
    public struct AudioRef {}
    public struct SceneRef {}
    public struct ItemRow {}
    public struct ItemNameRow {}
    public struct EnemyRow {}
    public struct TableRef<Row> where Row : struct {}

    // 同じ Behaviour 内で共有できる参照。コールバックを越えて残す参照はフィールドに保持する
    public sealed class State
    {
        public State(double value = 0.0) { Value = value; }
        public double Value;
        public State Next, Other;
    }

    public struct Float2
    {
        public float X, Y;
        public Float2(float x, float y) { X = x; Y = y; }
    }

    public struct Float3
    {
        public float X, Y, Z;
        public Float3(float x, float y, float z) { X = x; Y = y; Z = z; }
    }

    public sealed class LocalTransform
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
    }

    public struct Collision
    {
        public bool IsTrigger { get; }
    }

    public abstract class Behaviour
    {
        protected float DeltaTime => default;
        protected ulong StateCount => default;
        protected LocalTransform Transform => default;
        protected void SetMainCamera() {}
        protected void SetMainCamera(string name) {}
        protected void TrySetMainCamera(string name) {}
        protected bool Exists(ObjectRef target) => default;
        protected bool IsOther(Collision collision, ObjectRef expected) => default;
        protected void Label(float x, float y, float width, float height, string text) {}
        protected bool Button(float x, float y, float width, float height, string text) => default;
        protected void Bar(float x, float y, float width, float height, float fraction) {}
        protected void Report(uint severity, string message) {}
        protected virtual void Start() {}
        protected virtual void OnEnable() {}
        protected virtual void OnDisable() {}
        protected virtual void OnCollisionEnter(Collision collision) {}
        protected virtual void OnCollisionStay(Collision collision) {}
        protected virtual void OnCollisionExit(Collision collision) {}
        protected abstract void Update();
    }
}

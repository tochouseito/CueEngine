namespace Cue
{
    public partial struct Float2
    {
        public static Float2 operator +(Float2 a, Float2 b) => default;
        public static Float2 operator -(Float2 a, Float2 b) => default;
        public static Float2 operator -(Float2 a) => default;
        public static Float2 operator *(Float2 a, float scale) => default;
        public static Float2 operator *(float scale, Float2 a) => default;
        public static Float2 operator /(Float2 a, float scale) => default;
    }

    public partial struct Float3
    {
        public static Float3 operator +(Float3 a, Float3 b) => default;
        public static Float3 operator -(Float3 a, Float3 b) => default;
        public static Float3 operator -(Float3 a) => default;
        public static Float3 operator *(Float3 a, float scale) => default;
        public static Float3 operator *(float scale, Float3 a) => default;
        public static Float3 operator /(Float3 a, float scale) => default;
    }

    // 回転角はラジアン、行列変換は行ベクトルを左から掛ける
    public struct Quaternion
    {
        public float X, Y, Z, W;
        public static Quaternion Identity => default;
        public static Quaternion AngleAxis(float radians, Float3 axis) => default;
        public static Quaternion Euler(Float3 radians) => default;
        public static Quaternion Slerp(Quaternion a, Quaternion b, float t) => default;
        public static Quaternion operator *(Quaternion a, Quaternion b) => default;
        public Float3 Rotate(Float3 value) => default;
    }
    public struct Matrix4x4
    {
        public static Matrix4x4 Identity => default;
        public static Matrix4x4 Translation(Float3 xyz) => default;
        public static Matrix4x4 Scale(Float3 xyz) => default;
        public static Matrix4x4 Rotation(Quaternion q) => default;
        public static Matrix4x4 operator *(Matrix4x4 a, Matrix4x4 b) => default;
        public Float3 TransformPoint(Float3 point) => default;
        public Float3 TransformDirection(Float3 direction) => default;
        public Matrix4x4 Inverse() => default;
    }
    public static class MathUtil
    {
        public static float Dot(Float2 a, Float2 b) => default;
        public static float Dot(Float3 a, Float3 b) => default;
        public static Float3 Cross(Float3 a, Float3 b) => default;
        public static float Length(Float2 v) => default;
        public static float Length(Float3 v) => default;
        public static Float2 Normalize(Float2 v) => default;
        public static Float3 Normalize(Float3 v) => default;
        public static Float2 Lerp(Float2 a, Float2 b, float t) => default;
        public static Float3 Lerp(Float3 a, Float3 b, float t) => default;
        public static float Lerp(float a, float b, float t) => default;
        public static float Radians(float degrees) => default;
        public static float Degrees(float radians) => default;
    }
    // 各 Behaviour が独立した乱数系列を持つ
    public abstract partial class Behaviour
    {
        protected void SetRandomSeed(ulong seed) {}
        protected int RandomRange(int minInclusive, int maxInclusive) => default;
        protected float RandomRange(float minInclusive, float maxExclusive) => default;
    }
}

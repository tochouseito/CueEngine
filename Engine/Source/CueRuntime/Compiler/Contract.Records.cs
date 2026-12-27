namespace Cue
{
    // 末尾が改行の空白区切り一行を厳密に扱う。壊れたセーブを暗黙に既定値へ変換しない
    public static class TextRecord
    {
        public static int Count(string text) => default;
        public static string Field(string text, int index) => default;
        public static int Number(string text, int index, int fallback) => default;
        public static bool IsKey(string text, int maxBytes) => default;
        public static bool IsId(string text) => default;
    }
    public abstract partial class Behaviour
    {
        protected bool LaunchFlag(string name) => default;
    }
}

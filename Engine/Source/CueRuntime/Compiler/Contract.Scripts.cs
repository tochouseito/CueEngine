namespace Cue
{
    public abstract partial class Behaviour
    {
        // 同型を複数割り当てている場合は instanceId を指定する
        protected T GetScript<T>(ObjectRef target, string instanceId = "") where T : Behaviour => default;
        protected T GetScript<T>(GameObject target, string instanceId = "") where T : Behaviour => default;
    }
}

#include <array>

#include <CueRuntime/ManagedState.h>
#include <Script/ModuleEntry.h>

/// @brief 参照の生存確認は C# 側の比較と例外で行う
cue::ScriptRegistration CueScriptRegister_References();

/// @brief 循環、参照の切断、例外時の回収、null 参照の診断を同じ実体で確認する
int main()
{
    // 外側の処理がローカル変数を所有したまま、再入先が最後のルートを切り離す
    cue::ManagedStateHeap heap;
    std::array<cue::ManagedRef, 1> roots{};
    {
        cue::ManagedStateHeap::Scope outer(heap, roots);
        const auto local = heap.create(12);
        roots[0] = local;
        {
            cue::ManagedStateHeap::Scope inner(heap, roots);
            roots[0] = {};
            heap.references_changed();
        }
        if (heap.count() != 1 || heap.get(local).value != 12)
        {
            return __LINE__;
        }
    }
    if (heap.count() != 0)
    {
        return __LINE__;
    }

    auto instance = CueScriptRegister_References().create();
    instance->start();
    instance->update();
    instance->update();
    try
    {
        instance->on_disable();
        return __LINE__;
    }
    catch (const cue::Error &error)
    {
        if (!error.operation.ends_with("intentional failure"))
        {
            return __LINE__;
        }
    }
    try
    {
        instance->on_enable();
    }
    catch (const cue::Error &error)
    {
        return error.operation == "Cue.State.null" ? 0 : __LINE__;
    }
    return __LINE__;
}

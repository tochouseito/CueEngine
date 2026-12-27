#include <Script/Module.h>

#include <cstdio>

cue::ScriptRegistration CueScriptRegister_ScriptArithmetic();

int main()
{
    auto script = CueScriptRegister_ScriptArithmetic().create();
    try
    {
        // 型検査用の Contract.cs にはヒープがないため生成側だけで評価順を確認する
        script->start();
    }
    catch (const cue::Error &error)
    {
        std::fprintf(stderr, "%s\n", error.operation.c_str());
        return 1;
    }

    // 例外の種別と元の行番号を比較用のスクリプトへ渡す
    for (auto action : {&cue::Behaviour::update, &cue::Behaviour::on_enable, &cue::Behaviour::on_disable})
    {
        try
        {
            ((*script).*action)();
            std::puts("Success");
        }
        catch (const cue::Error &error)
        {
            std::puts(error.operation.c_str());
        }
    }
    return 0;
}

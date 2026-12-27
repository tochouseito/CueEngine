#include <Script/ModuleEntry.h>

/// @brief C# の登録名から自動生成された関数
cue::ScriptRegistration CueScriptRegister_Callback();

/// @brief 実際の Script SDK 経由で設定と状態を引き継ぎ、指定行の例外を捕捉する
int main()
{
    auto registration = CueScriptRegister_Callback();
    const auto &type = registration.descriptor;
    if (type.typeId != "test.CueRuntime" || type.schemaVersion != 1 || type.properties.size() != 1 ||
        type.properties[0].propertyId != "weight" || registration.setters.size() != 1)
    {
        return __LINE__;
    }
    auto instance = registration.create();
    auto value = type.properties[0].default_value();
    value.number = 2.0;
    if (registration.setters[0](*instance, value).has_value())
    {
        return __LINE__;
    }
    value.number = 0.75;
    if (!registration.setters[0](*instance, value).has_value())
    {
        return __LINE__;
    }
    instance->start();
    try
    {
        instance->update();
    }
    catch (const cue::Error &error)
    {
        return error.operation == "Callback.cs(21): callback limit" ? 0 : __LINE__;
    }
    return __LINE__;
}

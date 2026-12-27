#include <GameRuntime/GameSession.h>

#include <chrono>
#include <cstdio>
#include <string_view>
#include <utility>

#include <Script/ModuleEntry.h>

cue::ScriptRegistration CueScriptRegister_Battle();
cue::ScriptRegistration CueScriptRegister_Observer();
cue::ScriptRegistration CueScriptRegister_Inventory();
CUE_DEFINE_SCRIPT_MODULE(CueScriptRegister_Inventory(), CueScriptRegister_Battle(), CueScriptRegister_Observer())

/// @brief 同一 Entity の複数割当を ID で区別し、生成した別翻訳単位の型とイベントを検証する
int run(std::string_view a_name, std::string_view a_expectedError)
{
    using namespace cue;
    using namespace std::chrono_literals;
    SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "ScriptProject";
    SceneObjectDescriptor hero;
    hero.objectId = "9a00d731-7759-424c-9ade-fd086d624551";
    hero.name = a_name;
    hero.transform.emplace();
    hero.scripts = {{"fe601515-caaa-4bde-a56e-960d217a4345", "test.Inventory", 1, true, {}},
                    {"3ce1feb2-e711-4ca3-9698-2b32e0d9637c", "test.Battle", 1, true, {}},
                    {"6a40d599-6be6-47bd-b4b5-d07691ad26ea", "test.Battle", 1, true, {}},
                    {"426453b4-1a35-43a8-80aa-13575f281013", "test.Observer", 1, true, {}}};
    descriptor.objects.push_back(std::move(hero));
    auto scene = Scene::create(std::move(descriptor));
    auto runtime = RuntimeGameModule::from_static(CueScriptGetModule);
    if (!scene.has_value() || !runtime.has_value())
    {
        return 1;
    }
    int starts = 0;
    int calls = 0;
    auto created = GameSession::create(*scene.try_value(), runtime.take_value(), [&](const ScriptDiagnostic &a_diagnostic)
    {
        std::fprintf(stderr, "%.*s\n", static_cast<int>(a_diagnostic.text.size()), a_diagnostic.text.data());
        starts += a_diagnostic.text == "battle-start";
        calls += a_diagnostic.text == "observer-ok";
    });
    if (!created.has_value())
    {
        std::fprintf(stderr, "%s\n", created.try_error()->operation.c_str());
        return 2;
    }
    auto session = created.take_value();
    for (int tick = 0; tick < 4; ++tick)
    {
        auto result = session->update(16ms);
        if (!result.has_value())
        {
            std::fprintf(stderr, "%s\n", result.try_error()->operation.c_str());
            const auto &message = result.try_error()->operation;
            if (a_expectedError.empty() || message.find(a_expectedError) == std::string::npos ||
                (a_name == "Recursive" && (message.find("Battle.cs") == std::string::npos ||
                                            message.find("Observer.cs") == std::string::npos)))
            {
                return 3;
            }
            // 失敗した Session は終了時にも、最初の失敗をそのまま返す
            auto stopped = session->shutdown();
            return !stopped.has_value() && stopped.try_error()->operation == message && !session->is_running() ? 0 : 5;
        }
    }
    return session->shutdown().has_value() && a_expectedError.empty() && starts == 2 && calls == 4 ? 0 : 4;
}


/// @brief 失敗後も新たな Session を起動できることを含めて確認する
int main()
{
    if (const int result = run("Zero", "Math.normalize.vector.zero_length"))
    {
        return result;
    }
    if (const int result = run("Recursive", "ScriptEvent.publish.reentrant"))
    {
        return result;
    }
    return run("Hero", {});
}

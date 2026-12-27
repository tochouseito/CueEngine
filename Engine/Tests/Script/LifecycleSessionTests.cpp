#include <GameRuntime/GameSession.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include <Scene/Scene.h>
#include <ScriptRuntime/Windows/WindowsGameModule.h>

extern "C" CueScriptStatus CUE_SCRIPT_CALL CueScriptGetModule(std::uint32_t, CueScriptModuleApi *) noexcept;

namespace
{
constexpr const char *k_actor = "9a00d731-7759-424c-9ade-fd086d624551";
constexpr const char *k_script = "3ce1feb2-e711-4ca3-9698-2b32e0d9637c";

/// @brief Kinematic を原点から右の Trigger、原点、左の壁へ動かす Scene を作る
cue::Result<cue::Scene> scene()
{
    cue::SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Lifecycle";
    cue::SceneObjectDescriptor actor;
    actor.objectId = k_actor;
    actor.name = "Actor";
    actor.transform.emplace();
    actor.collider.emplace();
    actor.rigidBody.emplace().motion = cue::SceneRigidBodyMotion::Kinematic;
    actor.scripts.push_back({k_script, "test.Lifecycle"});
    cue::SceneObjectDescriptor trigger;
    trigger.objectId = "35f6ad62-88f0-49dc-b067-f318c116eb61";
    trigger.name = "Trigger";
    trigger.transform.emplace().position.x = 2;
    trigger.collider.emplace().isTrigger = true;
    cue::SceneObjectDescriptor wall;
    wall.objectId = "59b9559f-4b65-458d-9cde-00a57296e077";
    wall.name = "Wall";
    wall.transform.emplace().position.x = -2;
    wall.collider.emplace();
    descriptor.objects = {std::move(actor), std::move(trigger), std::move(wall)};
    return cue::Scene::create(std::move(descriptor));
}

/// @brief 入力捕捉を解除・復帰させ、接触を含む各 Tick と停止時の通知を連結する
bool run(const cue::Scene &a_scene, std::unique_ptr<cue::RuntimeGameModule> a_module, std::string &a_trace)
{
    const auto record = [&](const cue::ScriptDiagnostic &a_event)
    {
        if (a_event.instanceId == k_script)
        {
            a_trace.append(a_event.text);
            a_trace += ' ';
        }
    };
    auto started = cue::GameSession::create(a_scene, std::move(a_module), record);
    if (!started.has_value())
    {
        std::fprintf(stderr, "%s\n", started.try_error()->operation.c_str());
        return false;
    }
    auto session = started.take_value();
    const auto tick = [&](float a_x, bool a_captured)
    {
        cue::math::floatTransform local;
        local.position.x = a_x;
        cue::GameInputFrame input;
        input.isCaptured = a_captured;
        a_trace += "| ";
        return session->set_transform(k_actor, local).has_value() &&
               session->update(std::chrono::nanoseconds(16666667), input).has_value();
    };
    if (!tick(0, true) || !tick(2, false) || !tick(2, true) || !tick(0, true) || !tick(-4, true))
    {
        return false;
    }
    a_trace += "| ";
    return session->completed_ticks() == 5 && session->shutdown().has_value() && session->shutdown().has_value();
}
} // namespace

/// @brief Play の動的 DLL と製品 App の静的登録を同じ GameSession で実行し、両方を期待順と照合する
int main(int a_count, char **a_arguments)
{
    if (a_count != 2)
    {
        return 1;
    }
    auto path = cue::Path::create(a_arguments[1]);
    auto definition = scene();
    if (!path.has_value() || !definition.has_value())
    {
        return 1;
    }
    auto dynamic = cue::load_windows_game_module(*path.try_value());
    auto linked = cue::RuntimeGameModule::from_static(CueScriptGetModule);
    constexpr auto expected = "Awake Start Enable | Fixed Update Late | Blur Pause Fixed Update Enter Late "
                              "| Resume Focus Fixed Update Stay Late | Fixed Update Exit Late "
                              "| Fixed Update Collision Late | Disable Stop Destroy ";
    std::string play;
    std::string app;
    if (!dynamic.has_value() || !linked.has_value() || !run(*definition.try_value(), dynamic.take_value(), play) ||
        !run(*definition.try_value(), linked.take_value(), app) || play != expected || app != play)
    {
        std::fprintf(stderr, "Play DLL: %s\nApp static: %s\n", play.c_str(), app.c_str());
        return 1;
    }
    return 0;
}

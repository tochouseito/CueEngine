#include <GameRuntime/GameSession.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>

#include <Jobs/JobSystem.h>
#include <Platform/Waiter.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <SceneRuntime/NavigationBake.h>
#include <Script/Module.h>

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Navigation session %d: %s\n", __LINE__, #__VA_ARGS__);                               \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

std::unique_ptr<cue::ScriptModule> g_module;
int g_status = 0;
constexpr auto k_actor = "32503828-cc97-4f42-9c41-81722890c703";
constexpr auto k_wall = "bc702a39-bc60-4fe3-a74b-86169b326f02";

CueScriptStatus CUE_SCRIPT_CALL entry(std::uint32_t a_version, CueScriptModuleApi *a_api)
{
    return g_module->get_api(a_version, *a_api);
}

// 生成コードと同じ Script ABI を通し、Script 更新後の Transform 反映と経路の無効化を検査する
class Probe final : public cue::Behaviour
{
  public:
    void start() override
    {
        navigate_to(8.0f, 0.0f, 0.0f);
    }

    void update() override
    {
        g_status = navigation_status();
    }
};

/// @brief 復元後の障害物移動を Worker で再構築し、完了結果の適用前に取り消す
int check_rebuild(const cue::Scene &a_scene, std::uint32_t a_workers)
{
    using namespace std::chrono_literals;
    auto factory = cue::create_windows_thread_factory();
    auto waiter = cue::create_windows_waiter();
    CHECK(factory.has_value() && waiter.has_value());
    auto created = cue::JobSystem::create({.workerCount = a_workers, .maxOutstandingJobs = 2},
                                          **factory.try_value(), **waiter.try_value());
    CHECK(created.has_value());
    auto jobs = created.take_value();
    auto module = cue::RuntimeGameModule::from_static(entry);
    CHECK(module.has_value());
    cue::SceneLoadingConfig config;
    config.jobs = jobs.get();
    auto session = cue::GameSession::create(a_scene, module.take_value(), {}, nullptr, std::move(config));
    CHECK(session.has_value());
    auto game = session.take_value();
    const auto until = [&](int a_status)
    {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        do
        {
            if (!game->update(16ms).has_value())
            {
                return false;
            }
            if (g_status == a_status)
            {
                return true;
            }
            if (a_workers && g_status == 1)
            {
                std::this_thread::sleep_for(1ms);
            }
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };
    g_status = 0;
    CHECK(until(2));
    auto wall = game->read_transform(k_wall);
    CHECK(wall.has_value());
    const auto open = *wall.try_value();
    auto closed = open;
    closed.scale.z = 12;
    CHECK(game->set_transform(k_wall, closed).has_value());
    CHECK(until(4));
    auto stopped = game->read_transform(k_actor);
    CHECK(stopped.has_value());
    if (a_workers)
    {
        // 1 本の Worker を保留して新規経路の Job が本当に非同期投入されていることを確認する
        const auto release = std::make_shared<std::atomic<bool>>(false);
        auto gate = jobs->submit([release](std::stop_token a_stop)
        {
            while (!release->load() && !a_stop.stop_requested())
            {
                std::this_thread::sleep_for(1ms);
            }
            return cue::Result<void>::success();
        });
        CHECK(gate.has_value());
        CHECK(game->set_transform(k_wall, open).has_value());
        CHECK(game->update(16ms).has_value() && game->update(16ms).has_value() && g_status == 1);
        auto extra = jobs->submit([](std::stop_token) { return cue::Result<void>::success(); });
        CHECK(!extra.has_value() && extra.try_error()->operation == "JobSystem.submit.full");
        CHECK(game->set_transform(k_wall, closed).has_value());
        CHECK(game->update(16ms).has_value());
        release->store(true);
        CHECK(jobs->wait(*gate.try_value()).has_value());
        CHECK(until(4));
        auto still = game->read_transform(k_actor);
        CHECK(still.has_value() && still.try_value()->position == stopped.try_value()->position);
    }
    CHECK(game->set_transform(k_wall, open).has_value());
    CHECK(until(3));
    auto destination = game->read_transform(k_actor);
    CHECK(destination.has_value() && destination.try_value()->position.x > 7.8f);
    // 更新直後に Session の所有物を全て破棄してから Worker を回収する
    CHECK(game->set_transform(k_wall, closed).has_value() && game->update(16ms).has_value());
    CHECK(game->shutdown().has_value());
    game.reset();
    CHECK(jobs->shutdown().has_value());
    return 0;
}
} // namespace

int main(int a_argc, char **a_argv)
{
    using namespace std::chrono_literals;
    CHECK(a_argc == 2);
    std::ifstream file(a_argv[1]);
    CHECK(file);
    const std::string text(std::istreambuf_iterator<char>{file}, {});
    const auto original = cue::Scene::parse(text);
    CHECK(original.has_value());
    const auto saved = original.try_value()->serialize();
    CHECK(saved.has_value());
    const auto loaded = cue::Scene::parse(*saved.try_value());
    CHECK(loaded.has_value());
    CHECK(loaded.try_value()->descriptor().objects.size() == 5);

    auto registration =
        cue::ScriptModule::create({cue::make_script_registration<Probe>({"sample.Chase", "Navigation", 1, {}})});
    CHECK(registration.has_value());
    g_module = registration.take_value();
    auto module = cue::RuntimeGameModule::from_static(entry);
    CHECK(module.has_value());
    auto session = cue::GameSession::create(*loaded.try_value(), module.take_value(), {}, nullptr);
    CHECK(session.has_value());
    const auto game = session.take_value();
    for (int i = 0; i < 15; ++i)
    {
        CHECK(game->update(16ms).has_value());
    }
    CHECK(g_status == 2);

    // 壁で完全に分断したら停止し、壁を戻すと既存の要求で再び経路を探す
    auto wall = game->read_transform(k_wall);
    CHECK(wall.has_value());
    const auto previous = *wall.try_value();
    wall.try_value()->scale.z = 12;
    CHECK(game->set_transform(k_wall, *wall.try_value()).has_value());
    for (int i = 0; i < 10; ++i)
    {
        CHECK(game->update(16ms).has_value());
    }
    CHECK(g_status == 4);
    auto stopped = game->read_transform(k_actor);
    CHECK(stopped.has_value() && stopped.try_value()->position.x < -5);
    CHECK(game->set_transform(k_wall, previous).has_value());
    for (int i = 0; i < 600 && g_status != 3; ++i)
    {
        CHECK(game->update(16ms).has_value());
    }
    auto arrived = game->read_transform(k_actor);
    CHECK(g_status == 3 && arrived.has_value() && arrived.try_value()->position.x > 7.8f);
    CHECK(game->shutdown().has_value());

    // 同じ Scene の床でも、別のグループからは利用できない
    auto descriptor = loaded.try_value()->descriptor();
    descriptor.objects[2].navigation->connectionGroup = 5;
    auto isolated = cue::Scene::create(descriptor);
    auto other = cue::RuntimeGameModule::from_static(entry);
    CHECK(isolated.has_value() && other.has_value());
    auto split = cue::GameSession::create(*isolated.try_value(), other.take_value());
    CHECK(split.has_value());
    CHECK((*split.try_value())->update(16ms).has_value() && (*split.try_value())->update(16ms).has_value());
    CHECK(g_status == 4);
    CHECK((*split.try_value())->shutdown().has_value());

    // Editor と同じ変換で Bake、再読込、復元し、静的 Model と Collider の双方を通す
    descriptor.objects[0].navigation->connectionGroup = 5;
    descriptor.objects[0].navigation->source = cue::NavigationSource::StaticMesh;
    descriptor.objects[1].navigation->connectionGroup = 5;
    descriptor.objects[1].navigation->source = cue::NavigationSource::Collider;
    descriptor.objects[1].collider.emplace();
    auto bake = cue::bake_scene_navigation(descriptor);
    CHECK(bake.has_value() && !bake.try_value()->empty());
    descriptor.navigationBake = bake.take_value();
    auto baked = cue::Scene::create(descriptor);
    CHECK(baked.has_value());
    auto textWithBake = baked.try_value()->serialize();
    CHECK(textWithBake.has_value());
    auto restored = cue::Scene::parse(*textWithBake.try_value());
    CHECK(restored.has_value() && restored.try_value()->descriptor().navigationBake == descriptor.navigationBake);
    CHECK(check_rebuild(*restored.try_value(), 0) == 0);
    CHECK(check_rebuild(*restored.try_value(), 1) == 0);
    return 0;
}

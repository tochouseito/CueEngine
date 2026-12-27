#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <Scene/Scene.h>
#include <ScriptPlay/PlayClient.h>

/// @brief Editor と同じ Embedded 設定で DLL と Scene を子プロセスに渡す
int main(int argc, char **argv)
{
    using namespace std::chrono_literals;
    if (argc != 5)
    {
        return 1;
    }
    std::ifstream file(argv[3], std::ios::binary);
    auto scene = cue::Scene::parse(std::string(std::istreambuf_iterator<char>(file), {}));
    if (!scene.has_value())
    {
        std::fprintf(stderr, "parse %s\n", scene.try_error()->operation.c_str());
        return 2;
    }
    auto host = cue::Path::create(argv[1]), module = cue::Path::create(argv[2]), content = cue::Path::create(argv[4]);
    if (!host.has_value() || !module.has_value() || !content.has_value())
    {
        return 7;
    }
    auto result = cue::PlayClient::create({host.take_value(), module.take_value(), true, 300, true,
                                           cue::ScriptConfiguration::Development, content.take_value(),
                                           "15ccb6ef-0846-4509-8733-657b0fdb6209"});
    if (!result.has_value())
    {
        return 3;
    }
    auto client = result.take_value();
    if (!client->start(*scene.try_value()).has_value())
    {
        return 4;
    }
    std::printf("READY %lu\n", static_cast<unsigned long>(client->process_id()));
    std::fflush(stdout);
    const auto end = std::chrono::steady_clock::now() + 60s;
    while (std::chrono::steady_clock::now() < end)
    {
        if (!client->poll().has_value() || client->state() == cue::PlayState::Failed)
        {
            std::fprintf(stderr, "Play error %.*s\n", static_cast<int>(client->error().size()), client->error().data());
            return 5;
        }
        if (client->state() == cue::PlayState::Stopped)
        {
            return 0;
        }
        std::this_thread::sleep_for(1ms);
    }
    return 6;
}

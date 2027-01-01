#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>

#include <Scene/Scene.h>
#include <ScriptPlay/PlayClient.h>

/// @brief Editor と同じ Embedded 設定で DLL と Scene を子プロセスに渡す
int main(int a_count, char **a_args)
{
    using namespace std::chrono_literals;
    if (a_count != 5 && a_count != 7)
    {
        return 1;
    }
    std::uint32_t ticks = 300;
    std::string projectId = "15ccb6ef-0846-4509-8733-657b0fdb6209";
    if (a_count == 7)
    {
        projectId = a_args[5];
        const std::string_view count = a_args[6];
        const auto end = count.data() + count.size();
        const auto parsed = std::from_chars(count.data(), end, ticks);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !ticks)
        {
            return 1;
        }
    }
    std::ifstream file(a_args[3], std::ios::binary);
    auto scene = cue::Scene::parse(std::string(std::istreambuf_iterator<char>(file), {}));
    if (!scene.has_value())
    {
        std::fprintf(stderr, "parse %s\n", scene.try_error()->operation.c_str());
        return 2;
    }
    auto host = cue::Path::create(a_args[1]), module = cue::Path::create(a_args[2]), content = cue::Path::create(a_args[4]);
    if (!host.has_value() || !module.has_value() || !content.has_value())
    {
        return 7;
    }
    auto result = cue::PlayClient::create({host.take_value(), module.take_value(), true, ticks, true,
                                           cue::ScriptConfiguration::Development, content.take_value(), projectId});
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

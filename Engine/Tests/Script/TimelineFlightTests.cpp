#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <Editor/EditorApplication.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <ScriptPlay/PlayClient.h>

namespace
{
/// @brief 失敗した操作を保存・子起動のどちらでも失わない
template <class T> T require(cue::Result<T> a_result)
{
    if (!a_result.has_value())
    {
        throw *a_result.try_error();
    }
    if constexpr (!std::same_as<T, void>)
    {
        return a_result.take_value();
    }
}

/// @brief 空の演出リストから CueEditor の追加操作を行い、発行する Timeline ID だけをサンプルと揃える
int author(cue::IFileSystem &a_files, const cue::Scene &a_source, const cue::Path &a_dest)
{
    auto base = a_source.descriptor();
    const auto timelines = std::move(base.timelines);
    base.timelines.clear();
    cue::EditorApplicationConfig config;
    config.contentRoot = a_dest.parent().parent();
    std::size_t next = 0;
    config.generateId = [&] { return cue::Result<std::string>::success(timelines.at(next++).id); };
    auto editor =
        require(cue::EditorApplication::create(require(cue::Scene::create(std::move(base))), std::move(config)));
    for (auto timeline : timelines)
    {
        timeline.id.clear();
        require(
            editor->edit_timeline({a_source.descriptor().sceneId, editor->document().revision(), std::move(timeline)}));
    }
    // 使用中の Scene を上書きしない。初回保存では未使用の出力先だけを許可する
    require(editor->save_scene(a_files, a_dest));
    require(editor->open_scene(a_files, a_dest));
    return timelines.size() == 2 && next == timelines.size() &&
                   require(editor->document().scene().serialize()) == require(a_source.serialize())
               ? 0
               : 2;
}

/// @brief 通知列と独立に、実際の描画用データで編隊、切り替え途中の視点、二色の粒子を確認する
int play(const cue::Scene &a_scene, const cue::Path &a_content, cue::Path a_host, cue::Path a_module)
{
    using namespace std::chrono_literals;
    auto client = require(cue::PlayClient::create({std::move(a_host),
                                                   std::move(a_module),
                                                   true,
                                                   0,
                                                   true,
                                                   {},
                                                   a_content,
                                                   "336a1000-a0b1-4c25-86d9-000000000000"}));
    require(client->start(a_scene));
    bool complete = false;
    bool blend = false;
    bool bank = false;
    bool ion = false;
    bool burst = false;
    bool visible = false;
    int spawned = 0;
    int removed = 0;
    bool audio = false;
    const auto deadline = std::chrono::steady_clock::now() + 40s;
    while (std::chrono::steady_clock::now() < deadline && client->state() != cue::PlayState::Failed)
    {
        require(client->poll());
        if (client->state() == cue::PlayState::Stopped)
        {
            break;
        }
        if (const auto *frame = client->view_snapshot())
        {
            const auto &view = frame->render;
            audio |= frame->hasAudioOutput;
            // 機体と目印の 4 個に、3 機の胴と灯火が加わる。フレーム数でなく出入りを数える
            if (!visible && view.objects.size() == 10)
            {
                ++spawned;
                visible = true;
            }
            else if (visible && view.objects.size() == 4)
            {
                ++removed;
                visible = false;
            }
            if (view.camera)
            {
                const auto turn = std::abs(view.camera->view.values[0][2]);
                blend |= turn > 0.05f && turn < 0.45f;
                bank |= turn > 0.48f;
            }
            for (const auto &fx : view.effectEmitters)
            {
                ion |= fx.color[2] > fx.color[0];
                burst |= fx.color[0] > fx.color[2];
            }
        }
        if (!complete)
        {
            for (const auto &line : client->log_history())
            {
                if (line.ends_with("Flight|done"))
                {
                    complete = true;
                    break;
                }
            }
            if (complete)
            {
                require(client->stop());
            }
        }
        std::this_thread::sleep_for(2ms);
    }
    for (const auto &line : client->log_history())
    {
        std::puts(line.c_str());
    }
    std::printf("Flight snapshots: spawn=%d removed=%d blend=%d bank=%d ion=%d burst=%d audio=%d\n", spawned, removed,
                blend, bank, ion, burst, audio);
    if (!complete || client->state() != cue::PlayState::Stopped || client->dropped_logs())
    {
        std::fprintf(stderr, "Play failed: %.*s\n", static_cast<int>(client->error().size()), client->error().data());
        return 3;
    }
    return spawned == 3 && removed == 3 && blend && bank && ion && burst ? 0 : 4;
}
} // namespace

/// @brief 生成と起動を別プロセスに分け、再読込時に Editor 内の以前の Scene を使えないようにする
int wmain(int a_count, wchar_t **a_args)
{
    try
    {
        const auto path = [&](int a_index)
        { return require(cue::Path::create(require(cue::utf16_to_utf8(a_args[a_index])))); };
        if (a_count < 4)
        {
            return 1;
        }
        auto files = require(cue::create_windows_file_system());
        const auto source = path(2);
        std::ifstream file{std::filesystem::path(a_args[2]), std::ios::binary};
        auto scene = require(cue::Scene::parse(std::string(std::istreambuf_iterator<char>(file), {})));
        if (a_count == 4 && std::wstring_view(a_args[1]) == L"--author")
        {
            if (std::filesystem::exists(a_args[3]))
            {
                return 1;
            }
            return author(*files, scene, path(3));
        }
        if (a_count == 5 && std::wstring_view(a_args[1]) == L"--play")
        {
            cue::EditorApplicationConfig config;
            config.contentRoot = source.parent().parent();
            auto editor = require(cue::EditorApplication::create(std::move(scene), std::move(config)));
            require(editor->open_scene(*files, source));
            return play(editor->document().scene(), source.parent().parent(), path(3), path(4));
        }
    }
    catch (const cue::Error &a_error)
    {
        std::fprintf(stderr, "TimelineFlight: %s\n", a_error.operation.c_str());
    }
    return 1;
}

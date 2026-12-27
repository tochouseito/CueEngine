#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <thread>
#include <utility>

#include <Editor/EditorApplication.h>
#include <Foundation/BuiltinAssetId.h>
#include <Scene/Scene.h>
#include <ScriptPlay/PlayClient.h>

#include "../Editor/EditorTestSupport.h"
#include "../Scene/SceneFixtures.h"

namespace
{
/// @brief 起動・診断・停止の各段階に期限を設け、子の異常終了をタイムアウトと区別する
[[nodiscard]] bool wait_for(cue::PlayClient &a_client, cue::PlayState a_state, bool a_expectLog = false)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (!a_client.poll().has_value() || a_client.state() == cue::PlayState::Failed)
        {
            std::fprintf(stderr, "Play failure: %.*s\n", static_cast<int>(a_client.error().size()),
                         a_client.error().data());
            return false;
        }
        if (a_client.state() == a_state && (!a_expectLog || !a_client.log_history().empty()))
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}
} // namespace

/// @brief 実 DLL の型情報で Inspector の貼り付けを行い、再読込した設定を Play 子で実行する
int main(int a_count, char **a_arguments)
{
    using namespace cue;
    using namespace cue::tests;
    if (a_count != 3)
    {
        return 1;
    }
    auto host = Path::create(a_arguments[1]);
    auto module = Path::create(a_arguments[2]);
    if (!host.has_value() || !module.has_value())
    {
        return 2;
    }
    auto created = PlayClient::create({host.take_value(), *module.try_value(), true, 0, true});
    if (!created.has_value())
    {
        return 3;
    }
    auto client = created.take_value();
    if (!client->describe().has_value() || !wait_for(*client, PlayState::Stopped) || client->types().size() != 1)
    {
        return 4;
    }
    const auto type = client->types().front();
    if (type.typeId != "test.ReflectionProbe" || type.schemaVersion != 2 || type.properties.size() != 5 ||
        type.properties[2].metadata().reference != PropertyReferenceKind::Object ||
        type.properties[3].assetKind != ScriptAssetKind::Model || type.properties[4].access.isPersistent ||
        type.properties[0].presentation.heading != "Motion" ||
        type.properties[0].presentation.description != "Degrees per second" ||
        type.properties[0].presentation.previousId != "velocity" || !type.properties[4].presentation.isHidden ||
        type.properties[0].range != ScriptPropertyRange{0, 30, true})
    {
        return 5;
    }

    // 旧 Schema の保存値を Inspector の値で更新し、同じ操作履歴から元へ戻せることを確認する
    unsigned ids = 0;
    auto scene = Scene::parse(k_sceneText);
    if (!scene.has_value())
    {
        return 6;
    }
    auto app = EditorApplication::create(scene.take_value(), editor_config(ids));
    if (!app.has_value())
    {
        return 7;
    }
    auto editor = app.take_value();
    const ScriptDescriptor original{"6c78eb99-aee8-4602-9fba-66fa96080f99", type.typeId, 1, true, {}};
    const std::array<ScriptPropertyValue, 4> edits{
        {{"speed", ScriptPropertyKind::Number, 25},
         {"mode", ScriptPropertyKind::Enum, 0, false, "walk"},
         {"target", ScriptPropertyKind::Object, 0, false, std::string(k_cubeId)},
         {"mesh", ScriptPropertyKind::Asset, 0, false, std::string(k_cubeMeshId)}}};
    if (!editor->set_scripts(k_cubeId, {original}).has_value() ||
        !editor->set_script_values(k_cubeId, original.instanceId, type, std::span<const ScriptPropertyValue>(edits))
             .has_value() ||
        !editor->undo().has_value() || editor_object(*editor, k_cubeId).scripts.front() != original ||
        !editor->redo().has_value())
    {
        return 8;
    }
    const auto saved = editor_object(*editor, k_cubeId).scripts.front();
    if (saved.instanceId != original.instanceId || saved.schemaVersion != 2 || saved.properties.size() != edits.size())
    {
        return 9;
    }
    for (const auto speed : {0.5, 31.0})
    {
        auto invalid = edits;
        invalid[0].number = speed;
        if (editor->set_script_values(k_cubeId, original.instanceId, type,
                                      std::span<const ScriptPropertyValue>(invalid)).has_value() ||
            editor_object(*editor, k_cubeId).scripts.front() != saved)
            return 15;
    }

    auto text = editor->document().scene().serialize();
    if (!text.has_value())
    {
        return 10;
    }
    auto restored = Scene::parse(*text.try_value());
    if (!restored.has_value() || restored.try_value()->descriptor().objects.front().scripts.front() != saved)
    {
        return 11;
    }
    // Play 子から実際に Setter が適用されたことを示すログを受信し、正本は変更しない
    if (!client->start(*restored.try_value()).has_value() || !wait_for(*client, PlayState::Running, true))
    {
        return 12;
    }
    const auto expected = "[Info] [" + type.typeId + " / " + original.instanceId + "] ReflectionProbe.ready";
    const auto pid = client->process_id();
    const auto session = client->session_id();
    const auto loaded = [&](unsigned a_generation)
    {
        auto file = module.try_value()->utf8() + ".cue-play-" + std::to_string(pid) + "-" +
                    std::to_string(a_generation) + ".dll";
        return std::filesystem::exists(std::filesystem::path(std::u8string(file.begin(), file.end())));
    };
    const auto advance = [&](const auto &a_finished)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (!client->poll().has_value() || client->state() != PlayState::Running ||
                client->session_id() != session || client->process_id() != pid)
                return false;
            if (a_finished())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    if (client->log_history().front() != expected ||
        !advance([&]() { return client->log_history().back().ends_with("ReflectionProbe.edited"); }) || !loaded(1))
        return 16;
    // 既存の子と World を継続し、Script 内で更新した整数、Enum、参照、購読を一緒に復元する
    const auto reload = [&]()
    {
        return client->reload_module(*module.try_value()).has_value() &&
               !client->reload_module(*module.try_value()).has_value() &&
               advance([&]() { return !client->is_reloading(); });
    };
    if (!reload() || !client->reload_error().empty() || loaded(1) || !loaded(2) ||
        !advance([&]() { return client->log_history().back().ends_with("ReflectionProbe.restored"); }))
        return 17;
    const auto change = [&](double a_speed)
    {
        const auto sent =
            client->set_property(k_cubeId, original.instanceId, {"speed", ScriptPropertyKind::Number, a_speed});
        return sent.has_value() && advance(
                                       [&]()
                                       {
                                           const auto ack = client->take_acknowledgements();
                                           return ack.size() == 1 && ack.front().requestId == *sent.try_value() &&
                                                  ack.front().isAccepted;
                                       });
    };
    // 設定の範囲内でも候補の Start が拒否する。旧 DLL の Setter が動作し、次の交換が成功する
    if (!change(29) || !reload() || !client->reload_error().starts_with("Script.reload.initialization_api_unavailable") ||
        !loaded(2) || loaded(3) || !change(26) ||
        !reload() || !client->reload_error().empty() || loaded(2) || !loaded(4))
        return 18;
    if (!client->stop().has_value() || !wait_for(*client, PlayState::Stopped))
    {
        return 13;
    }
    if (loaded(4))
        return 19;
    const auto after = editor->document().scene().serialize();
    return after.has_value() && *text.try_value() == *after.try_value() ? 0 : 14;
}

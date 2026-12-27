#include <array>
#include <chrono>
#include <cstdio>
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
    auto created = PlayClient::create({host.take_value(), module.take_value(), true, 0, true});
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
        type.properties[3].assetKind != ScriptAssetKind::Model || type.properties[4].access.isPersistent)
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
    if (client->log_history().front() != expected || !client->stop().has_value() ||
        !wait_for(*client, PlayState::Stopped))
    {
        return 13;
    }
    const auto after = editor->document().scene().serialize();
    return after.has_value() && *text.try_value() == *after.try_value() ? 0 : 14;
}

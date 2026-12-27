#include <Editor/EditorApplication.h>

#include <algorithm>
#include <cstdio>
#include <thread>
#include <vector>

#include "EditorTestSupport.h"

#define CUE_EDITOR_SCRIPT_CHECK(...)                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Editor Script test line %d: %s\n", __LINE__, #__VA_ARGS__);                          \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief Script の割当・編集・削除、Undo / Redo、失敗時の正本維持と Owner Thread を検証する
int main()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    bool failWorld = false;
    auto created = EditorApplication::create(std::nullopt, editor_config(ids, &failWorld));
    CUE_EDITOR_SCRIPT_CHECK(created.has_value());
    auto app = created.take_value();
    const auto objectId = editor_value(app->add_cube());
    const auto baseline = editor_value(app->document().scene().serialize());
    ScriptDescriptor script;
    script.instanceId = "3ce1feb2-e711-4ca3-9698-2b32e0d9637c";
    script.typeId = "missing.RotateCube";
    script.properties.push_back({"speed", ScriptPropertyKind::Number, 45, false});
    CUE_EDITOR_SCRIPT_CHECK(app->set_scripts(objectId, {script}).has_value());
    CUE_EDITOR_SCRIPT_CHECK(editor_object(*app, objectId).scripts.front().typeId == "missing.RotateCube");
    CUE_EDITOR_SCRIPT_CHECK(app->document().scene().descriptor().formatVersion == 2);
    CUE_EDITOR_SCRIPT_CHECK(app->undo().has_value() && baseline == editor_value(app->document().scene().serialize()));
    CUE_EDITOR_SCRIPT_CHECK(app->redo().has_value() &&
                            editor_object(*app, objectId).scripts.front().properties.front().number == 45);
    const auto revision = app->document().revision();
    CUE_EDITOR_SCRIPT_CHECK(app->set_scripts(objectId, {script}).has_value());
    CUE_EDITOR_SCRIPT_CHECK(app->document().revision() == revision);

    // 候補 Preview の生成に失敗しても履歴・選択・正本を進めない
    const auto before = editor_value(app->document().scene().serialize());
    const auto instance = app->preview_instance();
    script.properties.front().number = 90;
    failWorld = true;
    CUE_EDITOR_SCRIPT_CHECK(!app->set_scripts(objectId, {script}).has_value());
    CUE_EDITOR_SCRIPT_CHECK(before == editor_value(app->document().scene().serialize()) &&
                            app->document().revision() == revision && app->preview_instance() == instance &&
                            app->document().selected_object_id() == objectId);
    failWorld = false;
    CUE_EDITOR_SCRIPT_CHECK(app->set_scripts(objectId, {script}).has_value());
    CUE_EDITOR_SCRIPT_CHECK(app->undo().has_value() &&
                            editor_object(*app, objectId).scripts.front().properties.front().number == 45);
    CUE_EDITOR_SCRIPT_CHECK(app->redo().has_value() &&
                            editor_object(*app, objectId).scripts.front().properties.front().number == 90);
    CUE_EDITOR_SCRIPT_CHECK(app->set_scripts(objectId, {}).has_value() &&
                            editor_object(*app, objectId).scripts.empty());
    CUE_EDITOR_SCRIPT_CHECK(app->undo().has_value() && editor_object(*app, objectId).scripts.size() == 1);
    CUE_EDITOR_SCRIPT_CHECK(!app->set_scripts("missing", {script}).has_value());

    // 同じ型の割当を入れ替えても、保存値と ID の組は保持する
    auto second = script;
    second.instanceId = "eaa62feb-cf9c-41eb-9f2b-4f41c397cd25";
    second.properties.front().number = 120;
    second.isEnabled = false;
    const std::vector<ScriptDescriptor> originalOrder{script, second};
    const std::vector<ScriptDescriptor> reversedOrder{second, script};
    CUE_EDITOR_SCRIPT_CHECK(app->set_scripts(objectId, originalOrder).has_value());
    CUE_EDITOR_SCRIPT_CHECK(app->set_scripts(objectId, reversedOrder).has_value());
    CUE_EDITOR_SCRIPT_CHECK(editor_object(*app, objectId).scripts == reversedOrder);
    CUE_EDITOR_SCRIPT_CHECK(app->undo().has_value() && editor_object(*app, objectId).scripts == originalOrder);
    CUE_EDITOR_SCRIPT_CHECK(app->redo().has_value() && editor_object(*app, objectId).scripts == reversedOrder);
    auto reloaded = Scene::parse(editor_value(app->document().scene().serialize()));
    CUE_EDITOR_SCRIPT_CHECK(reloaded.has_value());
    const auto &objects = reloaded.try_value()->descriptor().objects;
    const auto reloadedObject = std::ranges::find(objects, objectId, &SceneObjectDescriptor::objectId);
    CUE_EDITOR_SCRIPT_CHECK(reloadedObject != objects.end() && reloadedObject->scripts == reversedOrder);

    // ビルド前は ID だけを保存し、型情報を取得したあとに Inspector と実行側で同じ初期値を使う
    ScriptDescriptor pending{script.instanceId, "game.NewScript", 1, true, {}};
    CUE_EDITOR_SCRIPT_CHECK(app->set_scripts(objectId, {pending}).has_value());
    const auto restored = Scene::parse(editor_value(app->document().scene().serialize()));
    CUE_EDITOR_SCRIPT_CHECK(restored.has_value());
    const auto &pendingObjects = restored.try_value()->descriptor().objects;
    const auto found = std::ranges::find(pendingObjects, objectId, &SceneObjectDescriptor::objectId);
    CUE_EDITOR_SCRIPT_CHECK(found != pendingObjects.end() && found->scripts.front() == pending);
    ScriptTypeDescriptor current{pending.typeId, "New Script", 2,
                                 {{"amount", "Count", ScriptPropertyKind::Number, 2},
                                  {"mode", "Mode", ScriptPropertyKind::Boolean, 0, true},
                                  {"keep", "Keep", ScriptPropertyKind::Number, 10},
                                  {"step", "Step", ScriptPropertyKind::Number, 1}}};
    current.properties[0].range = {0, 10, true};
    current.properties[0].presentation.previousId = "count";
    current.properties[1].presentation.isHidden = true;
    current.properties[2].access.isEditable = false;
    current.properties[3].range = {0, 3};
    auto resolved = resolve_script_descriptor(pending, &current, ScriptPropertyScope::All);
    CUE_EDITOR_SCRIPT_CHECK(resolved.has_value() && resolved.try_value()->properties.front().number == 2);
    auto editable = resolve_script_descriptor(pending, &current, ScriptPropertyScope::Editable);
    CUE_EDITOR_SCRIPT_CHECK(editable.has_value() && editable.try_value()->properties.size() == 2);
    for (const auto number : {-1.0, 0.5, 11.0})
    {
        auto edit = apply_script_property_edit(pending, current, {"amount", ScriptPropertyKind::Number, number});
        CUE_EDITOR_SCRIPT_CHECK(!edit.has_value() && pending.properties.empty() && pending.schemaVersion == 1);
    }
    CUE_EDITOR_SCRIPT_CHECK(!apply_script_property_edit(pending, current, current.properties[1].default_value()).has_value());
    CUE_EDITOR_SCRIPT_CHECK(!apply_script_property_edit(pending, current, current.properties[2].default_value()).has_value());

    // 改名、型変更、削除、範囲の縮小を同時に確認し、明示適用前と Undo 後は元の保存値を維持する
    auto old = pending;
    old.properties = {{"count", ScriptPropertyKind::Number, 7}, {"mode", ScriptPropertyKind::Number, 1},
                      {"keep", ScriptPropertyKind::Number, 41}, {"step", ScriptPropertyKind::Number, 5},
                      {"removed", ScriptPropertyKind::Boolean}};
    CUE_EDITOR_SCRIPT_CHECK(app->set_scripts(objectId, {old}).has_value());
    CUE_EDITOR_SCRIPT_CHECK(!validate_script_binding(old, current).has_value());
    auto preview = preview_script_migration(old, current);
    CUE_EDITOR_SCRIPT_CHECK(preview.has_value() && preview.try_value()->changes.size() == 4);
    const auto &changes = preview.try_value()->changes;
    CUE_EDITOR_SCRIPT_CHECK(changes[0].keepsValue && changes[0].currentId == "amount" &&
                            changes[1].compatibility == ScriptPropertyCompatibility::KindChanged &&
                            !changes[2].keepsValue && changes[3].currentId.empty());
    const auto &candidate = preview.try_value()->candidate;
    CUE_EDITOR_SCRIPT_CHECK(editor_object(*app, objectId).scripts.front() == old &&
                            candidate.instanceId == old.instanceId && candidate.schemaVersion == 2 &&
                            candidate.properties.size() == 4 && candidate.properties[0].number == 7 &&
                            candidate.properties[1].boolean && candidate.properties[2].number == 41 &&
                            candidate.properties[3].number == 1 && validate_script_binding(candidate, current).has_value());
    CUE_EDITOR_SCRIPT_CHECK(app->set_scripts(objectId, {candidate}).has_value() && app->undo().has_value() &&
                            editor_object(*app, objectId).scripts.front() == old && app->redo().has_value() &&
                            editor_object(*app, objectId).scripts.front() == candidate);
    current.properties[2].presentation.previousId = "count";
    CUE_EDITOR_SCRIPT_CHECK(!preview_script_migration(old, current).has_value());

    script.instanceId = "invalid";
    CUE_EDITOR_SCRIPT_CHECK(!app->set_scripts(objectId, {script}).has_value());
    CUE_EDITOR_SCRIPT_CHECK(app->begin_transform_edit(objectId).has_value());
    CUE_EDITOR_SCRIPT_CHECK(!app->set_scripts(objectId, {}).has_value());
    CUE_EDITOR_SCRIPT_CHECK(app->cancel_transform_edit().has_value());
    bool wrongThread = false;
    std::thread worker(
        [&]()
        {
            const auto result = app->set_scripts(objectId, {});
            wrongThread = !result.has_value() && result.try_error()->category == ErrorCategory::WrongThread;
        });
    worker.join();
    CUE_EDITOR_SCRIPT_CHECK(wrongThread);
    CUE_EDITOR_SCRIPT_CHECK(app->shutdown().has_value() && !app->set_scripts(objectId, {}).has_value());
    return 0;
}

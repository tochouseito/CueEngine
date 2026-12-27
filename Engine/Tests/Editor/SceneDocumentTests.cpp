#include <Editor/SceneDocument.h>

#include <cstdio>
#include <string>

#include "EditorTestSupport.h"

#define CUE_DOCUMENT_CHECK(...)                                                                                        \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Document test line %d: %s\n", __LINE__, #__VA_ARGS__);                               \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 旧個数上限付近の文書を開き、本文上限の前後で不正な入力に差し替わらないことを確認する
int test_document_limits()
{
    using namespace cue;
    using namespace cue::tests;
    EditorMemoryFiles files;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto path = editor_value(Path::create("/Content/Scenes/Large.cuescene"));
    std::string body = "formatVersion=1\nsceneId=30000000-0000-4000-8000-000000000001\nname=Large\n";
    for (std::size_t count = 1; count <= 4097; ++count)
    {
        body += "[object 30000000-0000-4000-8000-" + std::to_string(100000000000ull + count) + "]\nname=Extra\n";
        if (count < 4096)
        {
            continue;
        }
        auto &entry = files.entries[path.utf8()];
        entry = {FileType::Regular, body + '#'};
        entry.text.resize(Scene::k_maxFileBytes - (4097 - count), 'x');
        CUE_DOCUMENT_CHECK(app->open_scene(files, path).has_value());
        CUE_DOCUMENT_CHECK(app->document().scene().descriptor().objects.size() == count);
        CUE_DOCUMENT_CHECK(app->save_scene(files, path).has_value());
        CUE_DOCUMENT_CHECK(app->open_scene(files, path).has_value());
        CUE_DOCUMENT_CHECK(app->document().scene().descriptor().objects.size() == count);
    }
    const auto revision = app->document().revision();
    files.entries[path.utf8()].text.resize(Scene::k_maxFileBytes + 1, 'x');
    const auto rejected = app->open_scene(files, path);
    CUE_DOCUMENT_CHECK(!rejected.has_value() && rejected.try_error()->operation.find(path.utf8()) != std::string::npos &&
                       rejected.try_error()->operation.find(std::to_string(Scene::k_maxFileBytes)) != std::string::npos);
    CUE_DOCUMENT_CHECK(app->document().revision() == revision && app->document().scene().descriptor().objects.size() == 4097);
    CUE_DOCUMENT_CHECK(app->shutdown().has_value());
    return 0;
}

/// @brief Undo 境界・Draft・保存基準・FileSystem 失敗の原子性を検証する
int main()
{
    CUE_DOCUMENT_CHECK(test_document_limits() == 0);
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    bool failWorld = false;
    auto created = EditorApplication::create(std::nullopt, editor_config(ids, &failWorld));
    CUE_DOCUMENT_CHECK(created.has_value());
    auto app = created.take_value();
    const auto cubeId = editor_value(app->add_cube());
    EditorMemoryFiles files;
    auto saveFile = editor_value(Path::create("/Content/Scenes/Cube.cuescene"));
    auto otherFile = editor_value(Path::create("/Content/Scenes/Other.cuescene"));
    CUE_DOCUMENT_CHECK(app->save_scene(files, saveFile).has_value() && !app->document().is_dirty());
    CUE_DOCUMENT_CHECK(app->document().file()->utf8() == saveFile.utf8());
    const auto savedText = files.entries[saveFile.utf8()].text;

    const auto instance = app->preview_instance();
    math::floatTransform value;
    CUE_DOCUMENT_CHECK(app->begin_transform_edit(cubeId).has_value());
    CUE_DOCUMENT_CHECK(!app->document().can_undo() && !app->document().can_redo());
    for (unsigned index = 1; index <= 5; ++index)
    {
        value.position.x = static_cast<float>(index);
        CUE_DOCUMENT_CHECK(app->preview_transform(value).has_value());
    }
    CUE_DOCUMENT_CHECK(app->preview_instance() == instance && app->document().is_dirty());
    CUE_DOCUMENT_CHECK(!app->add_cube().has_value() && !app->save_scene(files, saveFile).has_value());
    CUE_DOCUMENT_CHECK(app->commit_transform_edit().has_value() && app->document().can_undo());
    // 複数 Frame の Draft は一回で戻り、保存済み内容への復帰で Dirty が消える
    CUE_DOCUMENT_CHECK(app->undo().has_value() && !app->document().is_dirty());
    CUE_DOCUMENT_CHECK(editor_object(*app, cubeId).transform->position.x == 0);
    CUE_DOCUMENT_CHECK(app->redo().has_value() && editor_object(*app, cubeId).transform->position.x == 5);
    CUE_DOCUMENT_CHECK(app->save_scene(files, saveFile).has_value() && !app->document().is_dirty());
    CUE_DOCUMENT_CHECK(app->undo().has_value() && app->document().is_dirty());
    CUE_DOCUMENT_CHECK(app->redo().has_value() && !app->document().is_dirty());

    // Cancel は開始値と保存基準を復元し、Redo を捨てない
    CUE_DOCUMENT_CHECK(app->undo().has_value());
    CUE_DOCUMENT_CHECK(app->begin_transform_edit(cubeId).has_value());
    value.position.x = 99;
    CUE_DOCUMENT_CHECK(app->preview_transform(value).has_value());
    CUE_DOCUMENT_CHECK(app->cancel_transform_edit().has_value() && app->document().can_redo());
    CUE_DOCUMENT_CHECK(editor_object(*app, cubeId).transform->position.x == 0);
    CUE_DOCUMENT_CHECK(app->redo().has_value() && !app->document().is_dirty());

    value.position.x = 6;
    CUE_DOCUMENT_CHECK(app->set_transform(cubeId, value).has_value());
    const auto current = editor_value(app->document().scene().serialize());
    files.failSave = true;
    CUE_DOCUMENT_CHECK(!app->save_scene(files, otherFile).has_value());
    CUE_DOCUMENT_CHECK(app->document().file()->utf8() == saveFile.utf8() && app->document().is_dirty());
    CUE_DOCUMENT_CHECK(!files.entries.contains(otherFile.utf8()));
    files.failSave = false;
    files.isDurabilityConfirmed = false;
    auto unconfirmed = app->save_scene(files, otherFile);
    CUE_DOCUMENT_CHECK(unconfirmed.has_value() && !unconfirmed.try_value()->isDurabilityConfirmed);
    // 公開成功と電源断への耐久性は別契約。通常編集の保存基準は成功した内容へ更新する
    CUE_DOCUMENT_CHECK(app->document().file()->utf8() == otherFile.utf8() && !app->document().is_dirty());
    CUE_DOCUMENT_CHECK(files.entries[otherFile.utf8()].text == current);
    CUE_DOCUMENT_CHECK(app->undo().has_value() && app->document().is_dirty());
    CUE_DOCUMENT_CHECK(app->redo().has_value() && !app->document().is_dirty());
    files.isDurabilityConfirmed = true;
    bool rejectedReentry = false;
    files.onSave = [&]() { rejectedReentry = !app->new_scene().has_value(); };
    CUE_DOCUMENT_CHECK(app->save_scene(files, otherFile).has_value() && rejectedReentry);
    files.onSave = {};
    CUE_DOCUMENT_CHECK(!app->document().is_dirty());

    // 不正な保存先・Link・失敗した読み込みは Document / Preview を維持する
    const unsigned saves = files.saveCount;
    CUE_DOCUMENT_CHECK(!app->save_scene(files, editor_value(Path::create("/ContentOther/a.cuescene"))).has_value());
    CUE_DOCUMENT_CHECK(!app->save_scene(files, editor_value(Path::create("/Content/Scenes/a.txt"))).has_value());
    CUE_DOCUMENT_CHECK(!app->save_scene(files, editor_value(Path::create("/content/Scenes/a.cuescene"))).has_value());
    files.entries["/Content/Link"] = {FileType::Link, {}};
    CUE_DOCUMENT_CHECK(!app->save_scene(files, editor_value(Path::create("/Content/Link/a.cuescene"))).has_value());
    files.entries["/Content/Scenes/link.cuescene"] = {FileType::Link, {}};
    CUE_DOCUMENT_CHECK(
        !app->open_scene(files, editor_value(Path::create("/Content/Scenes/link.cuescene"))).has_value());
    CUE_DOCUMENT_CHECK(files.saveCount == saves);
    files.failRead = true;
    CUE_DOCUMENT_CHECK(!app->open_scene(files, saveFile).has_value());
    files.failRead = false;
    const auto beforeFailedOpen = app->preview_instance();
    failWorld = true;
    CUE_DOCUMENT_CHECK(!app->open_scene(files, saveFile).has_value());
    CUE_DOCUMENT_CHECK(editor_value(app->document().scene().serialize()) == current);
    CUE_DOCUMENT_CHECK(app->document().file()->utf8() == otherFile.utf8() &&
                       beforeFailedOpen == app->preview_instance());
    failWorld = false;
    files.entries["/Content/Scenes/bad.cuescene"] = {FileType::Regular, "formatVersion=999\n"};
    CUE_DOCUMENT_CHECK(!app->open_scene(files, editor_value(Path::create("/Content/Scenes/bad.cuescene"))).has_value());
    CUE_DOCUMENT_CHECK(app->open_scene(files, saveFile).has_value());
    CUE_DOCUMENT_CHECK(editor_value(app->document().scene().serialize()) == files.entries[saveFile.utf8()].text);
    CUE_DOCUMENT_CHECK(!app->document().is_dirty() && !app->document().can_undo() &&
                       app->document().selected_object_id().empty());
    CUE_DOCUMENT_CHECK(!savedText.empty());

    // 後から保存する Editor は、外部で変更済みの正本を上書きしない
    const auto original = files.entries[saveFile.utf8()].text;
    auto second = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    CUE_DOCUMENT_CHECK(second->open_scene(files, saveFile).has_value());
    CUE_DOCUMENT_CHECK(second->rename_object(cubeId, "Another Editor").has_value());
    CUE_DOCUMENT_CHECK(second->save_scene(files, saveFile).has_value());
    const auto external = files.entries[saveFile.utf8()].text;
    const auto conflict = app->save_scene(files, saveFile);
    CUE_DOCUMENT_CHECK(!conflict.has_value() && conflict.try_error()->operation == "Editor.document.external_change");
    CUE_DOCUMENT_CHECK(external != original && external == files.entries[saveFile.utf8()].text);
    files.entries[saveFile.utf8()].text = original;

    // 保存先だけを指定した起動では、既存 Scene の上書き確認と編集開始後の競合検出を両方行う
    auto initialConfig = editor_config(ids);
    initialConfig.sceneFile = saveFile;
    auto fresh = editor_value(EditorApplication::create(std::nullopt, initialConfig));
    CUE_DOCUMENT_CHECK(fresh->capture_initial_scene_file(files).has_value());
    CUE_DOCUMENT_CHECK(fresh->document().needs_overwrite_confirmation() && fresh->document().is_dirty());
    CUE_DOCUMENT_CHECK(!fresh->save_scene(files, saveFile).has_value());
    CUE_DOCUMENT_CHECK(!fresh->save_scene(files, otherFile).has_value());
    files.entries[saveFile.utf8()].text = external;
    CUE_DOCUMENT_CHECK(!fresh->save_scene(files, saveFile, true).has_value());
    CUE_DOCUMENT_CHECK(files.entries[saveFile.utf8()].text == external);
    files.entries[saveFile.utf8()].text = original;
    CUE_DOCUMENT_CHECK(fresh->save_scene(files, saveFile, true).has_value());
    CUE_DOCUMENT_CHECK(!fresh->document().needs_overwrite_confirmation() && !fresh->document().is_dirty());
    files.entries[saveFile.utf8()].text = original;

    // 初回保存までに他の Editor が同名 Scene を作成したら、暗黙の保存では置き換えない
    const auto lateFile = editor_value(Path::create("/Content/Scenes/Late.cuescene"));
    initialConfig.sceneFile = lateFile;
    fresh = editor_value(EditorApplication::create(std::nullopt, initialConfig));
    CUE_DOCUMENT_CHECK(fresh->capture_initial_scene_file(files).has_value());
    files.entries[lateFile.utf8()] = {FileType::Regular, external};
    CUE_DOCUMENT_CHECK(!fresh->capture_initial_scene_file(files).has_value());
    CUE_DOCUMENT_CHECK(!fresh->save_scene(files, lateFile).has_value());
    CUE_DOCUMENT_CHECK(files.entries[lateFile.utf8()].text == external);

    // 履歴を無制限に保持せず、128 回より古い状態には戻らない
    for (unsigned index = 1; index <= 140; ++index)
    {
        value.position.x = static_cast<float>(index + 10);
        CUE_DOCUMENT_CHECK(app->set_transform(cubeId, value).has_value());
    }
    unsigned undos = 0;
    while (app->document().can_undo())
    {
        CUE_DOCUMENT_CHECK(app->undo().has_value());
        ++undos;
    }
    CUE_DOCUMENT_CHECK(undos == SceneDocument::k_historyLimit);
    CUE_DOCUMENT_CHECK(editor_object(*app, cubeId).transform->position.x == 22);

    // 名前と親は永続 ID で追跡し、最初の親追加の Undo では形式と保存基準が戻る
    const auto parentId = editor_value(app->add_cube());
    value.position.x = 10;
    value.scale.x = 0;
    CUE_DOCUMENT_CHECK(app->set_transform(parentId, value).has_value());
    const auto beforeSingularReparent = app->document().revision();
    CUE_DOCUMENT_CHECK(!app->reparent_object(cubeId, parentId).has_value());
    CUE_DOCUMENT_CHECK(app->document().revision() == beforeSingularReparent &&
                       !editor_object(*app, cubeId).parentObjectId);
    value.scale.x = 1;
    CUE_DOCUMENT_CHECK(app->set_transform(parentId, value).has_value());
    CUE_DOCUMENT_CHECK(app->save_scene(files, saveFile).has_value());
    CUE_DOCUMENT_CHECK(app->reparent_object(cubeId, parentId).has_value());
    CUE_DOCUMENT_CHECK(app->document().scene().descriptor().formatVersion == 4);
    CUE_DOCUMENT_CHECK(editor_object(*app, cubeId).transform->position.x == 12);
    CUE_DOCUMENT_CHECK(editor_value(app->read_preview_world_pose(cubeId)).position.x == 22);
    CUE_DOCUMENT_CHECK(app->undo().has_value() && !app->document().is_dirty());
    CUE_DOCUMENT_CHECK(!editor_object(*app, cubeId).parentObjectId);
    CUE_DOCUMENT_CHECK(app->redo().has_value() && editor_object(*app, cubeId).parentObjectId == parentId);
    CUE_DOCUMENT_CHECK(!app->reparent_object(parentId, cubeId).has_value());
    CUE_DOCUMENT_CHECK(app->rename_object(cubeId, "Child Cube").has_value());
    CUE_DOCUMENT_CHECK(app->undo().has_value() && editor_object(*app, cubeId).name != "Child Cube");
    CUE_DOCUMENT_CHECK(app->redo().has_value() && editor_object(*app, cubeId).name == "Child Cube");

    // 親の変更が孫の Camera まで届き、親子を消しても Undo で定義順と選択が戻る
    const auto cameraId = app->document().scene().descriptor().objects.front().objectId;
    CUE_DOCUMENT_CHECK(editor_object(*app, cameraId).camera.has_value());
    const auto cameraPose = editor_value(app->read_preview_world_pose(cameraId));
    CUE_DOCUMENT_CHECK(app->reparent_object(cameraId, cubeId).has_value());
    value.position.x = 13;
    CUE_DOCUMENT_CHECK(app->set_transform(parentId, value).has_value());
    CUE_DOCUMENT_CHECK(editor_value(app->read_preview_world_pose(cubeId)).position.x == 25);
    CUE_DOCUMENT_CHECK(editor_value(app->read_preview_world_pose(cameraId)).position.x == cameraPose.position.x + 3);
    const auto snapshot = editor_value(app->preview_snapshot());
    CUE_DOCUMENT_CHECK(snapshot.camera && snapshot.camera->view.values[3][0] == -cameraPose.position.x - 3);
    CUE_DOCUMENT_CHECK(!editor_value(app->preview_snapshot(false, EditorPreviewCamera::GameView)).camera);
    CUE_DOCUMENT_CHECK(app->select_game_view_camera(cameraId).has_value());
    CUE_DOCUMENT_CHECK(app->game_view_camera_id() == cameraId);
    const auto gameView = editor_value(app->preview_snapshot(false, EditorPreviewCamera::GameView));
    CUE_DOCUMENT_CHECK(gameView.camera && gameView.camera->view == snapshot.camera->view);
    CUE_DOCUMENT_CHECK(!app->select_game_view_camera(cubeId).has_value() && app->game_view_camera_id() == cameraId);
    // 親より先に登録された孫も選び、追加・解除では Scene と Undo 履歴を変更しない
    const auto selectionRevision = app->document().revision();
    CUE_DOCUMENT_CHECK(app->select_object(parentId, EditorSelectionMode::Subtree).has_value());
    CUE_DOCUMENT_CHECK(app->document().selected_object_id() == parentId &&
                       app->document().secondary_selection().size() == 2 && app->document().is_selected(cameraId) &&
                       app->document().is_selected(cubeId));
    CUE_DOCUMENT_CHECK(!app->select_object("missing", EditorSelectionMode::Toggle).has_value());
    CUE_DOCUMENT_CHECK(!app->delete_object(cubeId, true).has_value());
    CUE_DOCUMENT_CHECK(app->select_object(cameraId, EditorSelectionMode::Toggle).has_value());
    CUE_DOCUMENT_CHECK(!app->document().is_selected(cameraId) && app->document().is_selected(cubeId));
    CUE_DOCUMENT_CHECK(app->select_object(cubeId, EditorSelectionMode::AddSubtree).has_value());
    CUE_DOCUMENT_CHECK(app->document().selected_object_id() == cubeId && app->document().is_selected(parentId) &&
                       app->document().secondary_selection().size() == 2);
    CUE_DOCUMENT_CHECK(app->select_object(cubeId, EditorSelectionMode::Toggle).has_value());
    CUE_DOCUMENT_CHECK(!app->document().is_selected(cubeId) && app->document().secondary_selection().size() == 1);
    CUE_DOCUMENT_CHECK(app->select_object(cubeId, EditorSelectionMode::Toggle).has_value());
    CUE_DOCUMENT_CHECK(app->document().revision() == selectionRevision);
    // 親子が同時に選択されていても一度だけ削除し、一度の Undo で選択を含めて復元する
    CUE_DOCUMENT_CHECK(app->delete_object(cubeId, true).has_value());
    CUE_DOCUMENT_CHECK(app->document().scene().descriptor().objects.empty() &&
                       app->document().secondary_selection().empty());
    CUE_DOCUMENT_CHECK(app->undo().has_value() && app->document().selected_object_id() == cubeId &&
                       app->document().secondary_selection().size() == 2);
    CUE_DOCUMENT_CHECK(app->redo().has_value() && app->document().scene().descriptor().objects.empty());
    CUE_DOCUMENT_CHECK(app->undo().has_value());
    CUE_DOCUMENT_CHECK(app->select_object(cameraId).has_value());
    CUE_DOCUMENT_CHECK(app->document().secondary_selection().empty());
    const auto hierarchyText = editor_value(app->document().scene().serialize());
    CUE_DOCUMENT_CHECK(app->delete_object(parentId).has_value() && app->document().selected_object_id().empty());
    CUE_DOCUMENT_CHECK(app->document().scene().descriptor().objects.empty());
    CUE_DOCUMENT_CHECK(app->undo().has_value() && app->document().selected_object_id() == cameraId);
    CUE_DOCUMENT_CHECK(editor_value(app->document().scene().serialize()) == hierarchyText);
    CUE_DOCUMENT_CHECK(app->redo().has_value() && app->document().scene().descriptor().objects.empty());
    CUE_DOCUMENT_CHECK(app->undo().has_value());

    CUE_DOCUMENT_CHECK(app->save_scene(files, saveFile).has_value());
    CUE_DOCUMENT_CHECK(app->open_scene(files, saveFile).has_value());
    CUE_DOCUMENT_CHECK(editor_value(app->document().scene().serialize()) == hierarchyText);
    CUE_DOCUMENT_CHECK(editor_object(*app, cubeId).name == "Child Cube");
    CUE_DOCUMENT_CHECK(editor_object(*app, cameraId).parentObjectId == cubeId);
    CUE_DOCUMENT_CHECK(editor_value(app->read_preview_world_pose(cameraId)).position.x == cameraPose.position.x + 3);
    CUE_DOCUMENT_CHECK(app->reparent_object(cubeId, {}).has_value());
    CUE_DOCUMENT_CHECK(!editor_object(*app, cubeId).parentObjectId);
    CUE_DOCUMENT_CHECK(editor_object(*app, cubeId).transform->position.x == 25);
    CUE_DOCUMENT_CHECK(app->undo().has_value() && !app->document().is_dirty());

    // 別 Camera を選んだときは既定候補に戻さず、選択中の設定とワールド姿勢を使う
    const auto secondCameraId = editor_value(app->add_cube());
    CUE_DOCUMENT_CHECK(app->add_component(secondCameraId, EditorComponentKind::Camera).has_value());
    math::floatTransform secondCamera;
    secondCamera.position = {5, 0, 8};
    CUE_DOCUMENT_CHECK(app->set_transform(secondCameraId, secondCamera).has_value());
    CUE_DOCUMENT_CHECK(app->save_scene(files, saveFile).has_value() && !app->document().is_dirty());
    CUE_DOCUMENT_CHECK(app->select_game_view_camera(secondCameraId).has_value() && !app->document().is_dirty());
    const auto secondView = editor_value(app->preview_snapshot(false, EditorPreviewCamera::GameView));
    CUE_DOCUMENT_CHECK(secondView.camera && secondView.camera->view.values[3][0] == -5);
    CUE_DOCUMENT_CHECK(app->delete_object(secondCameraId).has_value());
    CUE_DOCUMENT_CHECK(!editor_value(app->preview_snapshot(false, EditorPreviewCamera::GameView)).camera);
    CUE_DOCUMENT_CHECK(app->game_view_camera_id().empty() && editor_value(app->preview_snapshot()).camera.has_value());
    CUE_DOCUMENT_CHECK(app->select_game_view_camera(cameraId).has_value() && app->open_scene(files, saveFile).has_value());
    CUE_DOCUMENT_CHECK(app->game_view_camera_id().empty());
    CUE_DOCUMENT_CHECK(app->shutdown().has_value());
    return 0;
}

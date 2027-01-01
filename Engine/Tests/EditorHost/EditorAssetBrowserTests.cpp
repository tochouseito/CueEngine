#include "EditorAssetBrowser.h"
#include "EditorAssetWorkspace.h"
#include "EditorSceneRecovery.h"

#include <algorithm>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Assets/DataTable.h>
#include <Editor/EditorApplication.h>
#include <EditorIde/ScriptCreation.h>
#include <EditorIde/ScriptSource.h>
#include <Project/Project.h>

#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"

namespace
{
using namespace cue;

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Editor Asset Browser check failed at %d: %s\n", __LINE__, #__VA_ARGS__);             \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 既存 Scene を持つテスト用 Project の通常 File だけを作成する
bool write(IFileSystem &a_files, const Path &a_root, std::string_view a_file, std::string_view a_text)
{
    auto path = a_root.join(a_file);
    return path.has_value() && a_files.write_all(*path.try_value(), std::as_bytes(std::span(a_text)), true).has_value();
}

/// @brief Scene の書き換え後に Source Map の公開を失敗させ、巻き戻しを通す
struct FailingMapWrite final : tests::FileSystemProbe
{
    using FileSystemProbe::FileSystemProbe;

    /// @brief Source Map だけに公開失敗を注入する
    Result<FileSaveOutcome> replace_file(const Path &a_path, std::span<const std::byte> a_data) override
    {
        if (a_path.filename() == "ScriptSources.cueide")
            return Result<FileSaveOutcome>::failure({ErrorCategory::PlatformFailure, "Test.asset_map_failure"});
        return FileSystemProbe::replace_file(a_path, a_data);
    }
};

/// @brief 元の Asset の保全、複製 ID、Trash と復元、依存 Audio の巻戻しを確認する
int verify_asset_workspace(IFileSystem &a_files, const Project &a_project, const SceneDocument &a_document,
                           const Path &a_audio)
{
    const auto &content = a_project.content_directory();
    const auto notes = content.join("Notes.txt");
    const auto result = write(a_files, content, "Notes.txt", "Asset workspace note");
    CHECK(result && notes.has_value());
    const auto manage = [&](EditorAssetOperation a_kind, const Path &a_source, std::string_view a_destination)
    {
        return edit_asset_workspace(a_files, a_project, a_document, a_kind, a_source, a_destination);
    };
    CHECK(manage(EditorAssetOperation::CreateFolder, content, "Workspace").has_value());
    // 別の Prefab を編集中でも、親文書への経路を壊す操作は受け付けない
    const auto folder = content.join("Workspace");
    const auto parent = content.join("Workspace/Formation.cueprefab");
    CHECK(folder.has_value() && parent.has_value());
    const EditorDocumentLocation location{*parent.try_value()};
    for (const auto &path : {*folder.try_value(), *parent.try_value()})
    {
        const auto blocked = edit_asset_workspace(a_files, a_project, a_document, EditorAssetOperation::Rename, path,
                                                  "Moved", std::span{&location, 1});
        CHECK(!blocked.has_value() && blocked.try_error()->operation == "EditorAssets.scene_in_use");
    }
    CHECK(!manage(EditorAssetOperation::Rename, *notes.try_value(), "../Notes.txt").has_value());
    CHECK(manage(EditorAssetOperation::Rename, *notes.try_value(), "Renamed.txt").has_value());
    const auto renamed = content.join("Renamed.txt");
    const auto moved = content.join("Workspace/Renamed.txt");
    CHECK(manage(EditorAssetOperation::Move, *renamed.try_value(), "Workspace/Renamed.txt").has_value());
    CHECK(manage(EditorAssetOperation::Trash, *moved.try_value(), {}).has_value());
    auto absent = a_files.exists(*moved.try_value());
    CHECK(absent.has_value() && !*absent.try_value());
    auto trash = scan_asset_trash(a_files, a_project);
    CHECK(trash.has_value() && trash.try_value()->size() == 1);
    CHECK(trash.try_value()->front().original == "Workspace/Renamed.txt");
    CHECK(write(a_files, content, "Workspace/Renamed.txt", "Conflict"));
    CHECK(!manage(EditorAssetOperation::Restore, {}, trash.try_value()->front().id).has_value());
    CHECK(a_files.remove(*moved.try_value()).has_value());
    CHECK(manage(EditorAssetOperation::Restore, {}, trash.try_value()->front().id).has_value());
    auto restored = a_files.read_all(*moved.try_value());
    CHECK(restored.has_value() && restored.try_value()->size() == std::string_view("Asset workspace note").size());
    CHECK(!manage(EditorAssetOperation::Trash, a_audio, {}).has_value());
    auto audio = a_files.exists(a_audio);
    CHECK(audio.has_value() && *audio.try_value());
    // CSV の単独移動は製品 Cook の参照を壊す。両方を含む Folder の移動は相対参照を保てる
    const auto tableCsv = content.join("Data/Items.csv");
    const auto tables = content.join("Data");
    const auto movedTables = content.join("Workspace/Data");
    CHECK(!manage(EditorAssetOperation::Move, *tableCsv.try_value(), "Workspace/Items.csv").has_value());
    auto csvExists = a_files.exists(*tableCsv.try_value());
    CHECK(csvExists.has_value() && *csvExists.try_value());
    CHECK(manage(EditorAssetOperation::Move, *tables.try_value(), "Workspace/Data").has_value());
    CHECK(manage(EditorAssetOperation::Move, *movedTables.try_value(), "Data").has_value());
    const auto *startup = a_project.startup_scene_file();
    CHECK(startup && !manage(EditorAssetOperation::Move, *startup, "Workspace/Main.cuescene").has_value());
    CHECK(manage(EditorAssetOperation::Copy, *startup, "Workspace/Main.cuescene").has_value());
    const auto duplicated = content.join("Workspace/Main.cuescene");
    auto copy = Scene::load(a_files, *duplicated.try_value());
    CHECK(copy.has_value() && copy.try_value()->descriptor().sceneId != a_document.scene().descriptor().sceneId);
    CHECK(copy.try_value()->descriptor().objects.front().objectId == a_document.scene().descriptor().objects.front().objectId);
    CHECK(a_files.remove(*duplicated.try_value()).has_value());
    return 0;
}

/// @brief 復旧の Branch 分離と、外部変更正本への誤上書き防止を確認する
int verify_scene_recovery(IFileSystem &a_files, const Project &a_project, EditorApplication &a_editor,
                          const Path &a_scene, std::string_view a_sceneText)
{
    constexpr std::string_view branch = "ref: refs/heads/develop";
    const auto id = a_editor.document().scene().descriptor().objects.front().objectId;
    CHECK(a_editor.rename_object(id, "Recovered Cube").has_value());
    CHECK(write_scene_recovery(a_files, a_project, a_editor.document(), branch).has_value());
    auto found = has_scene_recovery(a_files, a_project, branch);
    auto otherBranch = has_scene_recovery(a_files, a_project, "ref: refs/heads/another");
    CHECK(found.has_value() && *found.try_value() && otherBranch.has_value() && !*otherBranch.try_value());
    // 復旧待ちの旧形式と現在の編集内容を別々に残す
    constexpr auto slot = "54ba2f1c-60f8-4bf6-b160-2fd1ae3ee76f";
    CHECK(write_scene_recovery(a_files, a_project, a_editor.document(), branch, slot).has_value());
    const auto records = list_scene_recoveries(a_files, a_project, branch);
    CHECK(records.has_value() && records.try_value()->size() == 2);
    CHECK(remove_scene_recovery(a_files, a_project, slot).has_value());
    CHECK(!remove_scene_recovery(a_files, a_project, "../bad").has_value());
    auto candidate = read_scene_recovery(a_files, a_project, branch);
    CHECK(candidate.has_value() && candidate.try_value()->second &&
          candidate.try_value()->second->utf8() == a_scene.utf8());
    CHECK(candidate.try_value()->first.descriptor().objects.front().name == "Recovered Cube");
    std::string external(a_sceneText);
    external.replace(external.find("name=Cube"), std::string_view("name=Cube").size(), "name=External");
    CHECK(a_files.write_all(a_scene, std::as_bytes(std::span(external))).has_value());
    auto recovered = read_scene_recovery(a_files, a_project, branch);
    CHECK(recovered.has_value() && !recovered.try_value()->second);
    CHECK(a_editor.restore_scene(std::move(recovered.try_value()->first), std::move(recovered.try_value()->second))
              .has_value());
    CHECK(a_editor.document().is_dirty() && !a_editor.document().file() &&
          a_editor.document().scene().descriptor().objects.front().name == "Recovered Cube");
    CHECK(remove_scene_recovery(a_files, a_project).has_value());
    CHECK(a_files.write_all(a_scene, std::as_bytes(std::span(a_sceneText))).has_value());
    CHECK(a_editor.open_scene(a_files, a_scene).has_value());

    // 自動保存から復旧しても Variant の基底が残り、同じファイルへ再保存できる
    auto base = a_project.content_directory().join("Base.cueprefab");
    auto elite = a_project.content_directory().join("Elite.cueprefab");
    CHECK(base.has_value() && elite.has_value());
    CHECK(a_editor.create_prefab(a_files, *base.try_value(), id).has_value());
    CHECK(a_editor.create_prefab_variant(a_files, *base.try_value(), *elite.try_value()).has_value());
    CHECK(a_editor.open_scene(a_files, *elite.try_value()).has_value());
    const auto &original = a_editor.document().scene().descriptor();
    const auto inherited = original.prefabBasePlacementId;
    CHECK(!inherited.empty() &&
          a_editor.rename_object(original.objects.front().objectId, "Recovered Elite").has_value());
    CHECK(write_scene_recovery(a_files, a_project, a_editor.document(), branch).has_value());
    std::string baseline;
    auto restored = read_scene_recovery(a_files, a_project, branch, {}, &baseline);
    CHECK(restored.has_value() && restored.try_value()->second && !baseline.empty() &&
          restored.try_value()->first.descriptor().prefabBasePlacementId == inherited);
    CHECK(a_editor
              .restore_scene(std::move(restored.try_value()->first), std::move(restored.try_value()->second),
                             std::move(baseline))
              .has_value());
    CHECK(a_editor.document().is_prefab() && a_editor.save_scene(a_files, *elite.try_value()).has_value());
    CHECK(a_editor.open_scene(a_files, *elite.try_value()).has_value());
    const auto &after = a_editor.document().scene().descriptor();
    CHECK(after.prefabBasePlacementId == inherited && after.objects.front().name == "Recovered Elite");
    // 古い復旧データは変更された原本に上書きせず、値と配置情報のある独立 Scene として取り出せる
    auto detached = read_scene_recovery(a_files, a_project, branch);
    CHECK(detached.has_value() && !detached.try_value()->second &&
          detached.try_value()->first.descriptor().prefabBasePlacementId.empty() &&
          detached.try_value()->first.descriptor().objects.front().prefabLink);
    CHECK(remove_scene_recovery(a_files, a_project).has_value());
    CHECK(a_editor.open_scene(a_files, a_scene).has_value());
    CHECK(a_files.remove(*elite.try_value()).has_value() && a_files.remove(*base.try_value()).has_value());
    return 0;
}
} // namespace

/// @brief 登録済み Script の表示、欠落、影響確認、競合・失敗時の保全と最後の型の削除を検証する
int main()
{
    tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    const auto &root = fixture.root;
    constexpr std::string_view projectText =
        "formatVersion=2\nprojectId=05241921-394d-4bd5-bf44-65e53292094b\nname=Asset Test\n"
        "applicationName=AssetTest\nsourceRoot=Source\ncontentRoot=Content\nstartupScene=Scenes/Main.cuescene\n"
        "gameTarget=CueGame_AssetTest\nengineVersion=0.1.0\nscriptMode=cue-runtime\n";
    constexpr std::string_view sceneText =
        "formatVersion=2\r\nsceneId=5b655272-4ad6-43f4-a90b-1cbb3392eb2d\r\nname=Main\r\n"
        "# Keep this comment\r\n\r\n[object 19ba7840-e9ee-4941-81f9-ca4cfdf8166a]\r\nname=Cube\r\nactive=true\r\n"
        "script.0b0d4772-370c-4631-b355-0a20712e4739.typeId=game.Move\r\n"
        "script.0b0d4772-370c-4631-b355-0a20712e4739.schemaVersion=1\r\n"
        "script.0b0d4772-370c-4631-b355-0a20712e4739.enabled=true\r\n";
    constexpr std::string_view catalogText =
        "formatVersion=2\r\n# Keep this catalog comment\r\nscript.game.Move=Move.cs\r\n"
        "registration.game.Move=Move\r\n";
    CHECK(write(files, root, "Game.cueproj", projectText));
    CHECK(write(files, root, "Content/Scenes/Main.cuescene", sceneText));
    CHECK(write(files, root, "Content/Scenes/Nested/Other.cuescene", sceneText));
    CHECK(write(files, root, "Content/Models/Prop.GLB", "Model source"));
    CHECK(write(files, root, "Content/Models/Legacy.OBJ", "Model source"));
    CHECK(write(files, root, "Content/Models/Room.FBX", "Scene model source"));
    CHECK(write(files, root, "Content/Models/Room.DDS", "Texture source"));
    CHECK(write(files, root, "Content/Models/External.gltf", "{}"));
    CHECK(write(files, root, "Source/CMakeLists.txt", "cue_add_game_scripts(CueGame_AssetTest)\n"));
    CHECK(write(files, root, "Source/ScriptSources.cueide", catalogText));
    CHECK(write(files, root, "Source/Move.cs", "// C# source\n"));
    CHECK(write(files, root, "Build/Windows/x64/Development/GameModule.cuebuild", "previous build"));
    auto projectFile = root.join("Game.cueproj");
    CHECK(projectFile.has_value());
    auto project = Project::load(files, *projectFile.try_value());
    CHECK(project.has_value() && project.try_value()->startup_scene_file());
    const auto &game = *project.try_value();
    const auto &sceneFile = *game.startup_scene_file();
    // PCM 16-bit mono の 2 Sample Frame。実物を使い、Import がファイル種別を確認する経路も通す
    constexpr char wav[]{
        'R', 'I', 'F', 'F', 40, 0, 0, 0, 'W', 'A', 'V', 'E',
        'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 1, 0,
        0x40, 0x1f, 0, 0, static_cast<char>(0x80), 0x3e, 0, 0,
        2, 0, 16, 0, 'd', 'a', 't', 'a', 4, 0, 0, 0, 0, 0, 0, 0};
    CHECK(write(files, root, "Content/Audio/Pickup.wav", std::string_view(wav, sizeof(wav))));
    auto audioPath = root.join("Content/Audio/Pickup.wav");
    CHECK(audioPath.has_value());
    auto importedAudio = import_audio(files, game.content_directory(), *audioPath.try_value(),
                                      "40000000-0000-4000-8000-000000000001");
    CHECK(importedAudio.has_value() && importedAudio.try_value()->definition.filename() == "Pickup.cuesound");
    auto loopedAudio = set_audio_loop(files, *importedAudio.try_value(), 1, 2);
    CHECK(loopedAudio.has_value());
    // 終了 0 は音源末尾。末尾から始めると空になるため、直前の 1〜2 Frame を保存したままにする
    const auto invalidLoop = set_audio_loop(files, *loopedAudio.try_value(), 2, 0);
    CHECK(!invalidLoop.has_value() && invalidLoop.try_error()->operation.starts_with("Audio.clip.loop_range"));
    // CSV の再取込を拒否した場合も、直前の正常な Snapshot と Asset ID を維持する
    const auto namesCsv = root.join("Content/Data/ItemNames.csv");
    const auto itemsCsv = root.join("Content/Data/Items.csv");
    CHECK(namesCsv.has_value() && itemsCsv.has_value());
    CHECK(write(files, root, "Content/Data/ItemNames.csv", "\xef\xbb\xbfkey,ja\r\nitems.sword,\"鉄の剣, 改\"\r\n"));
    CHECK(write(files, root, "Content/Data/Items.csv", "id,name_key,attack,price\niron_sword,items.sword,12,300\n"));
    auto names = import_data_table(files, game.content_directory(), *namesCsv.try_value(),
                                   "20000000-0000-4000-8000-000000000001");
    auto items = import_data_table(files, game.content_directory(), *itemsCsv.try_value(),
                                   "20000000-0000-4000-8000-000000000002");
    CHECK(names.has_value() && names.try_value()->snapshot.find("items.sword")->text == "鉄の剣, 改");
    CHECK(items.has_value() && items.try_value()->snapshot.find("iron_sword")->attack == 12);
    CHECK(write(files, root, "Content/Data/Items.csv", "id,name_key,attack,price\niron_sword,items.missing,15,300\n"));
    auto rejected = import_data_table(files, game.content_directory(), *itemsCsv.try_value(), {});
    CHECK(!rejected.has_value() && rejected.try_error()->operation.find(":2: name_key:") != std::string::npos);
    CHECK(!cook_data_tables(files, game.content_directory()).has_value());
    auto lastGood = read_data_table_asset(files, items.try_value()->definition);
    CHECK(lastGood.has_value() && lastGood.try_value()->snapshot.find("iron_sword")->attack == 12);
    CHECK(write(files, root, "Content/Data/Items.csv", "price,attack,id,name_key\n300,15,iron_sword,items.sword\n"));
    auto updated = import_data_table(files, game.content_directory(), *itemsCsv.try_value(), {});
    CHECK(updated.has_value() && updated.try_value()->assetId == items.try_value()->assetId &&
          updated.try_value()->snapshot.find("iron_sword")->attack == 15);
    // 列順や改行だけが変わっても、取り込んだ値が同じなら再取り込みは不要
    CHECK(write(files, root, "Content/Data/Items.csv", "id,name_key,attack,price\r\niron_sword,items.sword,15,300\r\n"));
    auto cooked = cook_data_tables(files, game.content_directory());
    CHECK(cooked.has_value() && cooked.try_value()->size() == 2);
    const auto payload = std::ranges::find(*cooked.try_value(), updated.try_value()->assetId, &CookedDataTable::assetId);
    CHECK(payload != cooked.try_value()->end());
    auto decoded = decode_data_table(payload->payload);
    CHECK(decoded.has_value() && decoded.try_value()->find("iron_sword")->attack == 15);
    const auto enemiesCsv = root.join("Content/Data/Enemies.csv");
    CHECK(enemiesCsv.has_value());
    CHECK(write(files, root, "Content/Data/ItemNames.csv",
                "key,ja,en\nitems.sword,鉄の剣,Iron Sword\nenemies.slime,スライム,Slime\n"));
    auto bilingual = import_data_table(files, game.content_directory(), *namesCsv.try_value(), {});
    CHECK(bilingual.has_value() && bilingual.try_value()->assetId == names.try_value()->assetId &&
          bilingual.try_value()->snapshot.hasEnglish &&
          bilingual.try_value()->snapshot.find("enemies.slime")->en == "Slime");
    CHECK(write(files, root, "Content/Data/ItemNames.csv",
                "key,ja,en\nitems.sword,鉄の剣,Steel Sword\nenemies.slime,スライム,Slime\n"));
    const auto staleNames = cook_data_tables(files, game.content_directory());
    CHECK(!staleNames.has_value() && staleNames.try_error()->operation.find("ItemNames.csv") != std::string::npos);
    CHECK(write(files, root, "Content/Data/ItemNames.csv",
                "key,ja,en\nenemies.slime,スライム,Slime\nitems.sword,鉄の剣,Iron Sword\n"));
    CHECK(write(files, root, "Content/Data/Enemies.csv",
                "id,name_key,hp,attack,attack_interval_ms\nslime,enemies.slime,15,2,1000\n"));
    auto enemies = import_data_table(files, game.content_directory(), *enemiesCsv.try_value(),
                                     "20000000-0000-4000-8000-000000000003");
    CHECK(enemies.has_value() && enemies.try_value()->snapshot.kind == DataTableKind::Enemies &&
          enemies.try_value()->snapshot.find("slime")->hp == 15 &&
          enemies.try_value()->namesAssetId == bilingual.try_value()->assetId);
    CHECK(write(files, root, "Content/Data/Enemies.csv",
                "attack_interval_ms,attack,name_key,id,hp\n1200,3,enemies.slime,slime,24\n"));
    const auto staleEnemy = cook_data_tables(files, game.content_directory());
    CHECK(!staleEnemy.has_value() && staleEnemy.try_error()->operation.find("Enemies.csv") != std::string::npos &&
          staleEnemy.try_error()->operation.find("Reimport Table") != std::string::npos);
    const auto previous = read_data_table_asset(files, enemies.try_value()->definition);
    CHECK(previous.has_value() && previous.try_value()->snapshot.find("slime")->hp == 15);
    const auto updatedEnemy = import_data_table(files, game.content_directory(), *enemiesCsv.try_value(), {});
    CHECK(updatedEnemy.has_value() && updatedEnemy.try_value()->assetId == enemies.try_value()->assetId &&
          updatedEnemy.try_value()->namesAssetId == bilingual.try_value()->assetId);
    auto cookedExtended = cook_data_tables(files, game.content_directory());
    CHECK(cookedExtended.has_value() && cookedExtended.try_value()->size() == 3);
    const auto enemyPayload = std::ranges::find(*cookedExtended.try_value(), enemies.try_value()->assetId,
                                               &CookedDataTable::assetId);
    CHECK(enemyPayload != cookedExtended.try_value()->end());
    auto decodedEnemy = decode_data_table(enemyPayload->payload);
    CHECK(decodedEnemy.has_value());
    const auto *slime = decodedEnemy.try_value()->find("slime");
    CHECK(slime && slime->hp == 24 && slime->attack == 3 && slime->attackIntervalMs == 1200);
    CHECK(write(files, root, "Content/Data/Enemies.csv",
                "id,name_key,hp,attack,attack_interval_ms\nslime,enemies.slime,24,3,0\n"));
    auto invalidEnemy = import_data_table(files, game.content_directory(), *enemiesCsv.try_value(), {});
    CHECK(!invalidEnemy.has_value() &&
          invalidEnemy.try_error()->operation.find(":2: attack_interval_ms:") != std::string::npos);
    const auto invalidCook = cook_data_tables(files, game.content_directory());
    CHECK(!invalidCook.has_value() &&
          invalidCook.try_error()->operation.find("Enemies.csv:2: attack_interval_ms:") != std::string::npos);
    auto existingEnemy = read_data_table_asset(files, enemies.try_value()->definition);
    CHECK(existingEnemy.has_value() && existingEnemy.try_value()->snapshot.find("slime")->hp == 24 &&
          existingEnemy.try_value()->assetId == enemies.try_value()->assetId &&
          existingEnemy.try_value()->namesAssetId == bilingual.try_value()->assetId);

    auto loaded = Scene::load(files, sceneFile);
    CHECK(loaded.has_value());
    unsigned nextId = 0;
    auto created = EditorApplication::create(
        loaded.take_value(), {sceneFile, game.content_directory(), [&]()
                              {
                                  char id[37]{};
                                  std::snprintf(id, sizeof(id), "34100000-0000-4000-8000-%012u", ++nextId);
                                  return Result<std::string>::success(id);
                              }});
    CHECK(created.has_value());
    auto editor = created.take_value();
    CHECK(verify_asset_workspace(files, game, editor->document(), *audioPath.try_value()) == 0);
    CHECK(verify_scene_recovery(files, game, *editor, sceneFile, sceneText) == 0);

    auto assets = scan_editor_assets(files, game);
    CHECK(assets.has_value() && assets.try_value()->size() == 2);
    const auto &content = assets.try_value()->front();
    const auto models = std::ranges::find(content.folders, "Models", &EditorAssetFolder::name);
    CHECK(models != content.folders.end() && models->assets.size() == 5);
    const auto glb = std::ranges::find(models->assets, "Prop.GLB", &EditorAsset::name);
    const auto obj = std::ranges::find(models->assets, "Legacy.OBJ", &EditorAsset::name);
    const auto gltf = std::ranges::find(models->assets, "External.gltf", &EditorAsset::name);
    const auto fbx = std::ranges::find(models->assets, "Room.FBX", &EditorAsset::name);
    const auto dds = std::ranges::find(models->assets, "Room.DDS", &EditorAsset::name);
    CHECK(glb != models->assets.end() && glb->kind == EditorAssetKind::ModelSource);
    CHECK(obj != models->assets.end() && obj->kind == EditorAssetKind::ModelSource);
    CHECK(fbx != models->assets.end() && fbx->kind == EditorAssetKind::FbxModelSource);
    CHECK(dds != models->assets.end() && dds->kind == EditorAssetKind::Texture);
    CHECK(gltf != models->assets.end() && gltf->kind == EditorAssetKind::File);
    const auto audioFolder = std::ranges::find(content.folders, "Audio", &EditorAssetFolder::name);
    CHECK(audioFolder != content.folders.end() && audioFolder->assets.size() == 2);
    const auto rawAudio = std::ranges::find(audioFolder->assets, "Pickup.wav", &EditorAsset::name);
    const auto audioClip = std::ranges::find(audioFolder->assets, "Pickup.cuesound", &EditorAsset::name);
    CHECK(rawAudio != audioFolder->assets.end() && rawAudio->kind == EditorAssetKind::AudioSource);
    CHECK(audioClip != audioFolder->assets.end() && audioClip->kind == EditorAssetKind::AudioClip);
    auto audioCatalog = AssetCatalog::load(files, game.content_directory());
    CHECK(audioCatalog.has_value() && audioCatalog.try_value()->audio_clips().size() == 1);
    CHECK(audioCatalog.try_value()->audio_clips().front().loopStartFrame == 1 &&
          audioCatalog.try_value()->audio_clips().front().loopEndFrame == 2);
    const auto references = collect_script_reference_choices(files, content, *audioCatalog.try_value());
    const auto audioReference = std::ranges::find(references, importedAudio.try_value()->assetId,
                                                 &EditorScriptReferenceChoice::id);
    CHECK(audioReference != references.end() && audioReference->assetKind == ScriptAssetKind::Audio &&
          audioReference->path.utf8() == audioClip->path.utf8());
    // Scene の編集時と Asset 再走査時に、参照先の消失と種類違いを同じイベントまで特定する
    SceneDescriptor sequence;
    const TimelineEvent sound{"33200000-0000-4000-8000-000000000003", "Pickup", TimelineEventKind::Audio,
                              1, 0, {}, audioReference->id};
    sequence.timelines = {{"33200000-0000-4000-8000-000000000001", "Intro", TimelineClock::Seconds, 2, {},
                           {{"33200000-0000-4000-8000-000000000002", "SE", {}, {sound}}}}};
    CHECK(timeline_asset_diagnostic(sequence, references).empty());
    CHECK(timeline_asset_diagnostic(sequence, {}).find(sound.id) != std::string::npos);
    sequence.timelines.front().tracks.front().events.front().kind = TimelineEventKind::Effect;
    CHECK(timeline_asset_diagnostic(sequence, references).find(sound.assetId) != std::string::npos);
    const auto &source = assets.try_value()->back();
    CHECK(source.assets.size() == 1 && source.assets.front().kind == EditorAssetKind::Script &&
          !source.assets.front().isMissing);
    auto scriptPath = game.source_directory().join("Move.cs");
    CHECK(scriptPath.has_value() && files.remove(*scriptPath.try_value()).has_value());
    auto missing = scan_editor_assets(files, game);
    CHECK(missing.has_value() && missing.try_value()->back().assets.front().isMissing);
    CHECK(write(files, root, "Source/Move.cs", "// C# source\n"));
    const auto &object = editor->document().scene().descriptor().objects.front();
    auto editedScripts = object.scripts;
    editedScripts.front().isEnabled = false;
    CHECK(editor->set_scripts(object.objectId, std::move(editedScripts)).has_value());
    auto unsaved = inspect_script_removal(files, game, editor->document(), "game.Move");
    CHECK(unsaved.has_value() && unsaved.try_value()->requiresSceneSave);
    CHECK(editor->undo().has_value());
    auto plan = inspect_script_removal(files, game, editor->document(), "game.Move");
    CHECK(plan.has_value() && plan.try_value()->files.size() == 1 && plan.try_value()->uses.size() == 2 &&
          plan.try_value()->activeScene && !plan.try_value()->requiresSceneSave);
    const auto reload = [&]() { return editor->open_scene(files, sceneFile); };

    // 確認後の外部修正がある場合、別の File も一切変更しない
    CHECK(write(files, root, "Source/Move.cs", "// C# source\n// External edit\n"));
    auto changed = execute_script_removal(files, game, editor->document(), *plan.try_value(), reload);
    CHECK(!changed.has_value() && changed.try_error()->operation == "EditorAssets.removal_changed");
    CHECK(write(files, root, "Source/Move.cs", "// C# source\n"));
    FailingMapWrite failing(files);
    auto failed = execute_script_removal(failing, game, editor->document(), *plan.try_value(), reload);
    CHECK(!failed.has_value() && failed.try_error()->operation == "Test.asset_map_failure");
    auto original = files.read_all(sceneFile);
    CHECK(original.has_value() && std::ranges::equal(*original.try_value(), std::as_bytes(std::span(sceneText))));
    CHECK(editor->document().scene().descriptor().objects.front().scripts.size() == 1);

    auto deleted = execute_script_removal(files, game, editor->document(), *plan.try_value(), reload);
    CHECK(deleted.has_value());
    CHECK(editor->document().scene().descriptor().objects.front().scripts.empty());
    auto map = load_script_source_map(files, game);
    CHECK(map.has_value() && map.try_value()->entries.empty() &&
          map.try_value()->text.find("# Keep") != std::string::npos);
    auto modified = files.read_all(sceneFile);
    const auto expected = sceneText.substr(0, sceneText.find("script."));
    CHECK(modified.has_value() && std::ranges::equal(*modified.try_value(), std::as_bytes(std::span(expected))));
    for (const auto *name : {"Source/Move.cs", "Build/Windows/x64/Development/GameModule.cuebuild"})
    {
        auto path = root.join(name);
        CHECK(path.has_value());
        auto info = files.stat(*path.try_value());
        CHECK(info.has_value() && !*info.try_value());
    }
    // 既存と同名の独立した Header があっても C# の生成と削除は .cs だけを対象にする
    CHECK(write(files, root, "Source/CMakeLists.txt", "cue_add_game_scripts(CueGame_AssetTest)\n"));
    CHECK(write(files, root, "Source/Move.h", "// unrelated\n"));
    auto runtime = Project::load(files, *projectFile.try_value());
    CHECK(runtime.has_value());
    const auto &runtimeProject = *runtime.try_value();
    for (const auto *name : {"event", "delegate", "Behaviour", "Start", "Update"})
    {
        CHECK(!create_script_source(files, runtimeProject, name).has_value());
    }
    auto scriptCreated = create_script_source(files, runtimeProject, "Move");
    CHECK(scriptCreated.has_value() && scriptCreated.try_value()->filename() == "Move.cs");
    auto runtimeMap = load_script_source_map(files, runtimeProject);
    CHECK(runtimeMap.has_value() && runtimeMap.try_value()->entries.size() == 1);
    auto removal = inspect_script_removal(files, runtimeProject, editor->document(), "game.Move");
    CHECK(removal.has_value() && removal.try_value()->files.size() == 1 &&
          removal.try_value()->files.front().ends_with("Move.cs"));
    CHECK(execute_script_removal(files, runtimeProject, editor->document(), *removal.try_value(), reload).has_value());
    auto unrelated = root.join("Source/Move.h");
    CHECK(unrelated.has_value() && files.read_all(*unrelated.try_value()).has_value());
    return 0;
}

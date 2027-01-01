#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <Editor/EditorApplication.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Scene/NestedPrefab.h>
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

void check(bool a_condition, const char *a_stage)
{
    if (!a_condition)
    {
        throw std::runtime_error(a_stage);
    }
}

/// @brief 新規プロジェクトに Editor の公開操作で検証データを作る
void author(cue::IFileSystem &a_files, const cue::Path &a_root, bool a_change)
{
    using namespace cue;
    const auto path = [&](const char *a_name) { return require(Path::create(a_root.utf8() + "/" + a_name)); };
    const auto weapon = path("Weapon.cueprefab");
    const auto enemy = path("Enemy.cueprefab");
    const auto variant = path("Elite.cueprefab");
    const auto group = path("Formation.cueprefab");
    const auto stage = path("Scenes/Additional.cuescene");
    const auto main = path("Scenes/Main.cuescene");
    unsigned counter = 0;
    const auto generate = [&]
    {
        char id[40]{};
        std::snprintf(id, sizeof(id), "342a1000-a0b1-4c25-86d9-%012u", ++counter);
        return Result<std::string>::success(id);
    };
    auto app = require(EditorApplication::create(std::nullopt, {.contentRoot = a_root, .generateId = generate}));
    const auto doc = [&]() -> const SceneDescriptor & { return app->document().scene().descriptor(); };
    const auto selected = [&] { return std::string(app->document().selected_object_id()); };
    const auto move = [&](std::string a_id, float a_x, float a_y, float a_z)
    {
        math::floatTransform transform;
        transform.position = {a_x, a_y, a_z};
        require(app->set_transform(a_id, transform));
    };
    if (a_change)
    {
        // 他の原本や Scene の保存を一切行わず、再 Cook が末端の変更を拾うか調べる
        require(app->open_scene(a_files, weapon));
        check(doc().sceneId.starts_with("342a1000-a0b1-4c25-86d9-") && doc().name == "Weapon" &&
                  doc().objects.size() == 2 && doc().objects.back().name == "Muzzle" &&
                  doc().objects.back().transform->position.y == 1,
              "weapon fixture");
        move(doc().objects.back().objectId, 0, 2, 0);
        require(app->save_scene(a_files, weapon));
        return;
    }
    const auto cube = [&](const char *a_name)
    {
        require(app->new_scene());
        auto id = require(app->add_cube());
        require(app->rename_object(id, a_name));
        return id;
    };
    // ルートの姿勢は配置固有。共有する発射位置は武器の子に置く
    const auto body = cube("Weapon");
    const auto muzzle = require(app->add_cube());
    require(app->rename_object(muzzle, "Muzzle"));
    require(app->reparent_object(muzzle, body));
    require(app->create_prefab(a_files, weapon, body));
    const auto enemyRoot = cube("Enemy");
    require(app->place_prefab(a_files, weapon));
    require(app->reparent_object(selected(), enemyRoot));
    require(app->create_prefab(a_files, enemy, enemyRoot));
    require(app->create_prefab_variant(a_files, enemy, variant));
    require(app->open_scene(a_files, variant));
    // 継承元の更新でも派生型の取り付け位置を残す
    move(doc().objects.front().objectId, 0, 0, 1);
    require(app->save_scene(a_files, variant));

    const auto leader = cube("Formation");
    const auto attach = [&](float a_x)
    {
        require(app->place_prefab(a_files, variant));
        const auto root = selected();
        require(app->reparent_object(root, leader));
        move(root, a_x, 0, 1);
        return doc().objects.back().objectId;
    };
    const auto left = attach(-1);
    const auto right = attach(1);
    ScriptDescriptor formation{.instanceId = require(generate()), .typeId = "test.Formation"};
    formation.properties = {{.propertyId = "left", .kind = ScriptPropertyKind::Object, .text = left},
                            {.propertyId = "right", .kind = ScriptPropertyKind::Object, .text = right}};
    require(app->set_scripts(leader, {formation}));
    require(app->create_prefab(a_files, group, leader));
    const auto groupId = require(Prefab::load(a_files, group)).objects().descriptor().sceneId;

    // 追加ロード側と起動側は同じ編隊に別々の X 座標を設定する
    require(app->new_scene("Additional"));
    const auto stageId = doc().sceneId;
    require(app->place_prefab(a_files, group));
    move(selected(), -8, 0, 0);
    require(app->save_scene(a_files, stage));
    require(app->new_scene("Main"));
    const auto camera = doc().objects.front().objectId;
    require(app->place_prefab(a_files, group));
    const auto placed = selected();
    move(placed, -4, 0, 0);
    ScriptDescriptor script{.instanceId = require(generate()), .typeId = "test.Workflow"};
    script.properties = {{.propertyId = "formation", .kind = ScriptPropertyKind::Prefab, .text = groupId},
                         {.propertyId = "stage", .kind = ScriptPropertyKind::Scene, .text = stageId},
                         {.propertyId = "placed", .kind = ScriptPropertyKind::Object, .text = placed}};
    require(app->set_scripts(camera, {script}));
    require(app->select_object(placed));
    require(app->select_game_view_camera(camera));
    require(app->save_scene(a_files, main));

    // 入れ子の編集から元の Scene に戻り、選択・カメラ・失敗時の履歴を確認する
    math::floatTransform eye;
    eye.position.x = 7;
    require(app->open_scene(a_files, group, eye));
    require(app->open_scene(a_files, variant));
    require(app->open_scene(a_files, enemy));
    require(app->open_scene(a_files, weapon));
    check(app->prefab_trail().size() == 4 && app->prefab_trail().front().sceneCamera->position.x == 7, "trail");
    const auto id = doc().objects.back().objectId;
    move(id, 0, 5, 0);
    check(!app->open_scene(a_files, path("Missing.cueprefab")).has_value() && app->prefab_trail().size() == 4 &&
              app->document().is_dirty(),
          "failed switch");
    require(app->open_scene(a_files, enemy));
    check(app->prefab_trail().size() == 3 && !app->document().is_dirty(), "discard");
    require(app->open_scene(a_files, weapon));
    check(doc().objects.back().transform->position.y == 0, "discarded placement");
    move(id, 0, 1, 0);
    require(app->save_scene(a_files, weapon));
    require(app->open_scene(a_files, main));
    check(app->prefab_trail().empty() && selected() == placed && app->game_view_camera_id() == camera,
          "return to scene");
    for (const auto &file : {main, stage})
    {
        require(app->open_scene(a_files, file));
        const auto before = require(app->document().scene().serialize());
        require(app->update_all_prefabs(a_files));
        const auto after = require(app->document().scene().serialize());
        check(before != after && app->document().is_dirty(), "synchronize");
        require(app->undo());
        check(before == require(app->document().scene().serialize()), "undo");
        require(app->redo());
        require(app->save_scene(a_files, file));
        require(app->open_scene(a_files, file));
        check(after == require(app->document().scene().serialize()), "reload");
        require(app->update_all_prefabs(a_files));
        check(!app->document().is_dirty() &&
                  doc().objects.at(1).transform->position.x == (file.utf8() == main.utf8() ? -4 : -8) &&
                  std::ranges::count_if(doc().objects, [](const auto &a_item)
                                        { return a_item.name == "Muzzle" && a_item.transform->position.y == 1; }) == 2,
              "placement overrides");
    }
}

/// @brief Play の実際の表示対象数と、ゲームから報告された参照・姿勢の検査結果を照合する
int play(const cue::Scene &a_scene, const cue::Path &a_content, cue::Path a_host, cue::Path a_module,
         std::string_view a_expected)
{
    using namespace std::chrono_literals;
    auto client = require(cue::PlayClient::create({std::move(a_host),
                                                   std::move(a_module),
                                                   true,
                                                   0,
                                                   true,
                                                   {},
                                                   a_content,
                                                   "342a1000-a0b1-4c25-86d9-000000000000"}));
    require(client->start(a_scene));
    bool complete = false;
    bool visible = false;
    bool initial = false;
    const float expectedHeight = a_expected == "Workflow|reused|1" ? 1.0f : 2.0f;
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
            // 起動、追加 Scene、C# 生成、プールの 4 編隊。それぞれ親 1 個と敵・武器・銃口の組が二つ
            if (frame->render.objects.size() == 28)
            {
                // プールの再貸出と左右の参照を照合した後にだけ、起動配置がこの高さに移る
                const auto &position = frame->render.objects.front().world.values[3];
                visible |= position[0] == -4.0f && position[1] == expectedHeight;
            }
        }
        for (const auto &line : client->log_history())
        {
            initial |= line.ends_with("Workflow|placed+loaded+spawned+pool");
            complete |= line.ends_with(a_expected);
        }
        if (initial && complete && visible && client->state() == cue::PlayState::Running)
        {
            require(client->stop());
        }
        std::this_thread::sleep_for(2ms);
    }
    for (const auto &line : client->log_history())
    {
        std::puts(line.c_str());
    }
    if (!initial || !complete || !visible || client->state() != cue::PlayState::Stopped || client->dropped_logs())
    {
        std::fprintf(stderr, "Play failed: visible=%d %.*s\n", visible, static_cast<int>(client->error().size()),
                     client->error().data());
        return 3;
    }
    return 0;
}
} // namespace

/// @brief 作成、再編集、Play を別プロセスで実行し、保存前のメモリを使い回さない
int wmain(int a_count, wchar_t **a_args)
{
    try
    {
        const auto path = [&](int a_index)
        { return require(cue::Path::create(require(cue::utf16_to_utf8(a_args[a_index])))); };
        if (a_count < 3)
        {
            return 1;
        }
        auto files = require(cue::create_windows_file_system());
        const std::wstring_view mode(a_args[1]);
        const auto source = path(2);
        if (a_count == 3 && (mode == L"--author" || mode == L"--change"))
        {
            author(*files, source, mode == L"--change");
            return 0;
        }
        if (a_count == 6 && mode == L"--play")
        {
            cue::EditorApplicationConfig config;
            config.contentRoot = source.parent().parent();
            auto editor =
                require(cue::EditorApplication::create(require(cue::Scene::load(*files, source)), std::move(config)));
            require(editor->open_scene(*files, source));
            const auto &scene = editor->document().scene();
            const auto updated = require(cue::resolve_scene_prefabs(*files, source.parent().parent(), scene));
            return play(updated ? *updated : scene, source.parent().parent(), path(3), path(4),
                        require(cue::utf16_to_utf8(a_args[5])));
        }
    }
    catch (const cue::Error &a_error)
    {
        std::fprintf(stderr, "PrefabWorkflow: %s\n", a_error.operation.c_str());
    }
    catch (const std::exception &a_error)
    {
        std::fprintf(stderr, "PrefabWorkflow: %s\n", a_error.what());
    }
    return 1;
}

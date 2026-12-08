#include <Editor/EditorApplication.h>

#include <array>
#include <cstdio>
#include <limits>
#include <thread>
#include <utility>

#include "EditorTestSupport.h"

#define CUE_EDITOR_CHECK(...)                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Editor test line %d: %s\n", __LINE__, #__VA_ARGS__);                                 \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief Component の前提・保存・履歴・失敗時の Preview 維持を確認する
static int test_add_components()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto cameraId = "10000000-0000-4000-8000-000000000001";
    constexpr auto meshId = "10000000-0000-4000-8000-000000000002";
    SceneDescriptor descriptor;
    descriptor.sceneId = "10000000-0000-4000-8000-000000000003";
    descriptor.name = "Add Components";
    SceneObjectDescriptor camera;
    camera.objectId = cameraId;
    camera.name = "Camera Target";
    SceneObjectDescriptor mesh;
    mesh.objectId = meshId;
    mesh.name = "Mesh Target";
    descriptor.objects = {camera, mesh};
    auto scene = Scene::create(std::move(descriptor));
    CUE_EDITOR_CHECK(scene.has_value());
    unsigned ids = 0;
    bool failWorld = false;
    auto created = EditorApplication::create(scene.take_value(), editor_config(ids, &failWorld));
    CUE_EDITOR_CHECK(created.has_value());
    auto app = created.take_value();
    CUE_EDITOR_CHECK(app->select_object(meshId).has_value());

    CUE_EDITOR_CHECK(app->add_component(meshId, EditorComponentKind::Mesh).has_value());
    CUE_EDITOR_CHECK(app->undo().has_value());
    CUE_EDITOR_CHECK(!app->document().can_undo() && editor_object(*app, meshId).transform);
    CUE_EDITOR_CHECK(app->add_component(cameraId, EditorComponentKind::Camera).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, cameraId).camera && editor_object(*app, cameraId).transform);

    const auto revision = app->document().revision();
    const auto instance = app->preview_instance();
    CUE_EDITOR_CHECK(!app->add_component(cameraId, EditorComponentKind::Camera).has_value());
    failWorld = true;
    CUE_EDITOR_CHECK(!app->add_component(meshId, EditorComponentKind::Mesh).has_value());
    failWorld = false;
    CUE_EDITOR_CHECK(app->document().revision() == revision && app->preview_instance() == instance &&
                     editor_object(*app, meshId).transform && !editor_object(*app, meshId).camera);

    CUE_EDITOR_CHECK(app->add_component(meshId, EditorComponentKind::Mesh).has_value());
    CUE_EDITOR_CHECK(app->document().selected_object_id() == meshId);
    auto preview = app->preview_snapshot();
    CUE_EDITOR_CHECK(preview.has_value() && preview.try_value()->camera && preview.try_value()->objects.size() == 1 &&
                     preview.try_value()->objects.front().meshId == k_cubeMeshId);
    CUE_EDITOR_CHECK(app->undo().has_value() && !editor_object(*app, meshId).mesh &&
                     editor_object(*app, meshId).transform);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, meshId).mesh &&
                     editor_object(*app, meshId).transform);

    EditorMemoryFiles files;
    const auto file = editor_value(Path::create("/Content/Scenes/Components.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, file).has_value());
    auto loaded = Scene::load(files, file);
    CUE_EDITOR_CHECK(loaded.has_value());
    const auto &objects = loaded.try_value()->descriptor().objects;
    CUE_EDITOR_CHECK(objects.size() == 2 && objects[0].camera && objects[0].transform && objects[1].mesh &&
                     objects[1].transform);

    constexpr auto material = "10000000-0000-4000-8000-000000000004";
    CUE_EDITOR_CHECK(app->set_material(meshId, material).has_value());
    CUE_EDITOR_CHECK(app->remove_component(cameraId, EditorComponentKind::Camera).has_value());
    CUE_EDITOR_CHECK(!editor_object(*app, cameraId).camera);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, cameraId).camera);
    CUE_EDITOR_CHECK(app->remove_component(meshId, EditorComponentKind::Mesh).has_value());
    CUE_EDITOR_CHECK(!editor_object(*app, meshId).mesh && !editor_object(*app, meshId).material &&
                     editor_object(*app, meshId).transform);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, meshId).mesh && editor_object(*app, meshId).material &&
                     editor_object(*app, meshId).material->assetId == material);
    CUE_EDITOR_CHECK(app->redo().has_value() && !editor_object(*app, meshId).mesh);
    CUE_EDITOR_CHECK(app->remove_component(cameraId, EditorComponentKind::Camera).has_value());
    CUE_EDITOR_CHECK(!editor_object(*app, cameraId).camera && editor_object(*app, cameraId).transform);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, cameraId).camera);
    return 0;
}

/// @brief Component の値だけを対象にし、Script の一括操作と失敗を同じ履歴境界で検証する
static int test_component_values()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto objectId = "20000000-0000-4000-8000-000000000001";
    constexpr auto firstId = "20000000-0000-4000-8000-000000000002";
    constexpr auto secondId = "20000000-0000-4000-8000-000000000003";
    constexpr auto materialId = "20000000-0000-4000-8000-000000000004";
    SceneDescriptor scene;
    scene.sceneId = "20000000-0000-4000-8000-000000000005";
    scene.name = "Component values";
    SceneObjectDescriptor object;
    object.objectId = objectId;
    object.name = "Cube";
    object.camera.emplace();
    object.mesh.emplace();
    object.material.emplace(SceneMaterialDescriptor{materialId});
    const ScriptTypeDescriptor type{"test.Values", "Values", 1,
        {{"speed", "Speed", ScriptPropertyKind::Number, 2}, {"enabled", "Enabled", ScriptPropertyKind::Boolean}}};
    const ScriptDescriptor first{firstId, type.typeId, 1, false, {{"speed", ScriptPropertyKind::Number, 4}}};
    const ScriptDescriptor second{secondId, type.typeId, 1, true, {{"speed", ScriptPropertyKind::Number, 8}}};
    object.scripts = {first, second};
    scene.objects.push_back(std::move(object));
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(editor_value(Scene::create(std::move(scene))), editor_config(ids)));
    const auto camera = SceneCameraDescriptor{math::degrees_to_radians(50.0f), 0.25f, 200.0f};
    CUE_EDITOR_CHECK(app->set_component_values(objectId, camera).has_value());
    const auto revision = app->document().revision();
    CUE_EDITOR_CHECK(app->set_component_values(objectId, camera).has_value() && app->document().revision() == revision);
    CUE_EDITOR_CHECK(!app->set_component_values(objectId, SceneCameraDescriptor{1.0f, 100.0f, 10.0f}).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, objectId).camera->nearClip == 0.25f && app->document().revision() == revision);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).camera->nearClip == 0.1f);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, objectId).camera->nearClip == 0.25f);
    CUE_EDITOR_CHECK(app->set_component_values(objectId, SceneMaterialDescriptor{}).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, objectId).mesh && !editor_object(*app, objectId).material);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).material->assetId == materialId);

    const std::array values{first.properties.front(), ScriptPropertyValue{"enabled", ScriptPropertyKind::Boolean, 0, true}};
    CUE_EDITOR_CHECK(app->set_script_values(objectId, secondId, type, std::span<const ScriptPropertyValue>(values)).has_value());
    const auto &applied = editor_object(*app, objectId).scripts;
    CUE_EDITOR_CHECK(applied.front() == first && applied.back().instanceId == secondId && applied.back().isEnabled &&
                     applied.back().properties.front().number == 4 && applied.back().properties.back().boolean);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).scripts.back() == second);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, objectId).scripts.back().properties.size() == 2);

    auto invalid = values;
    invalid.front().number = 10;
    invalid.back().kind = ScriptPropertyKind::Number;
    CUE_EDITOR_CHECK(!app->set_script_values(objectId, secondId, type,
                                            std::span<const ScriptPropertyValue>(invalid)).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, objectId).scripts.back().properties.front().number == 4);
    CUE_EDITOR_CHECK(app->set_script_values(objectId, secondId, type, std::nullopt).has_value());
    const auto &reset = editor_object(*app, objectId).scripts.back();
    CUE_EDITOR_CHECK(reset.instanceId == secondId && reset.isEnabled && reset.properties.front().number == 2 &&
                     !reset.properties.back().boolean);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).scripts.back().properties.front().number == 4);
    return 0;
}

/// @brief Scene 操作・Preview の同一性・失敗時維持と Owner Thread を検証する
int main()
{
    using namespace cue;
    using namespace cue::tests;
    CUE_EDITOR_CHECK(test_add_components() == 0);
    CUE_EDITOR_CHECK(test_component_values() == 0);
    unsigned ids = 0;
    bool failWorld = false;
    auto created = EditorApplication::create(std::nullopt, editor_config(ids, &failWorld));
    CUE_EDITOR_CHECK(created.has_value());
    auto app = created.take_value();
    CUE_EDITOR_CHECK(app->document().is_dirty() && !app->document().can_undo());
    CUE_EDITOR_CHECK(app->document().file() == nullptr && app->document().selected_object_id().empty());
    CUE_EDITOR_CHECK(app->document().scene().descriptor().objects.size() == 1);
    const auto &camera = app->document().scene().descriptor().objects.front();
    CUE_EDITOR_CHECK(camera.camera && camera.transform && camera.transform->position.z == 3);

    // Model の配置を取り消すと既定 Material と、それを加える前の保存形式も復元する
    constexpr std::string_view axisModel = "8f0d23e4-554f-447c-995e-e24fa1ea16da";
    constexpr std::string_view axisMaterial = "cbe1144b-8b60-4d33-89d0-f6824619480f";
    const auto axis = editor_value(app->add_mesh_object("Axis", axisModel, axisMaterial));
    auto axisPreview = app->preview_snapshot();
    CUE_EDITOR_CHECK(axisPreview.has_value() && axisPreview.try_value()->objects.size() == 1 &&
                     axisPreview.try_value()->objects[0].meshId == axisModel &&
                     axisPreview.try_value()->objects[0].materialId == axisMaterial);
    CUE_EDITOR_CHECK(app->document().scene().descriptor().formatVersion == 3);
    CUE_EDITOR_CHECK(app->undo().has_value() && app->document().scene().descriptor().formatVersion == 1 &&
                     app->document().scene().descriptor().objects.size() == 1);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, axis).material->assetId == axisMaterial &&
                     app->document().selected_object_id() == axis);
    CUE_EDITOR_CHECK(app->undo().has_value());

    auto cube = app->add_cube();
    CUE_EDITOR_CHECK(cube.has_value());
    const std::string cubeId = cube.take_value();
    CUE_EDITOR_CHECK(app->document().selected_object_id() == cubeId);
    CUE_EDITOR_CHECK(editor_object(*app, cubeId).mesh->assetId == k_cubeMeshId);
    const auto instance = *app->preview_instance();
    auto initialTransform = app->read_preview_transform(cubeId);
    CUE_EDITOR_CHECK(initialTransform.has_value());
    math::floatTransform value;
    value.position = {1, 2, 3};
    // Transform の変更は既存 Entity を維持し、行列 Cache まで同期する
    CUE_EDITOR_CHECK(app->set_transform(cubeId, value).has_value());
    CUE_EDITOR_CHECK(app->has_preview() && instance == *app->preview_instance());
    CUE_EDITOR_CHECK(editor_value(app->read_preview_transform(cubeId)).position == value.position);
    auto preview = app->preview_snapshot();
    CUE_EDITOR_CHECK(preview.has_value() && preview.try_value()->objects.front().world.values[3][0] == 1);
    CUE_EDITOR_CHECK(initialTransform.try_value()->position == math::float3{});
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, cubeId).transform->position.x == 0);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, cubeId).transform->position.x == 1);

    const auto beforeText = editor_value(app->document().scene().serialize());
    const auto beforeRevision = app->document().revision();
    value.position.x = std::numeric_limits<float>::quiet_NaN();
    CUE_EDITOR_CHECK(!app->set_transform(cubeId, value).has_value());
    CUE_EDITOR_CHECK(beforeText == editor_value(app->document().scene().serialize()));
    CUE_EDITOR_CHECK(beforeRevision == app->document().revision() && instance == *app->preview_instance());
    value.position.x = 1;
    value.rotation = {0, 0, 0, 0};
    CUE_EDITOR_CHECK(!app->set_transform(cubeId, value).has_value());
    value.rotation = {};
    value.scale = {-1, 0, 2};
    CUE_EDITOR_CHECK(app->set_transform(cubeId, value).has_value());

    // 候補 World の作成失敗は、選択・履歴・内容・Preview を全て保持する
    const auto previous = editor_value(app->document().scene().serialize());
    const auto revision = app->document().revision();
    failWorld = true;
    CUE_EDITOR_CHECK(!app->add_cube().has_value());
    CUE_EDITOR_CHECK(!app->new_scene().has_value());
    CUE_EDITOR_CHECK(previous == editor_value(app->document().scene().serialize()));
    CUE_EDITOR_CHECK(revision == app->document().revision() && instance == *app->preview_instance());
    CUE_EDITOR_CHECK(app->document().selected_object_id() == cubeId);
    failWorld = false;
    CUE_EDITOR_CHECK(app->select_object({}).has_value());
    CUE_EDITOR_CHECK(!app->select_object("missing").has_value());
    CUE_EDITOR_CHECK(app->document().selected_object_id().empty());

    // Add の Undo / Redo は UUID を再利用し、選択を永続 ID で復元する
    CUE_EDITOR_CHECK(app->new_scene().has_value());
    auto first = editor_value(app->add_cube());
    auto second = editor_value(app->add_cube());
    const auto third = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(editor_object(*app, first).name == "Cube");
    CUE_EDITOR_CHECK(editor_object(*app, second).name == "Cube(1)");
    CUE_EDITOR_CHECK(editor_object(*app, third).name == "Cube(2)");
    CUE_EDITOR_CHECK(app->undo().has_value() && app->document().selected_object_id() == second);
    failWorld = true;
    CUE_EDITOR_CHECK(!app->undo().has_value() && app->document().selected_object_id() == second);
    failWorld = false;
    CUE_EDITOR_CHECK(app->undo().has_value() && app->document().selected_object_id() == first);
    CUE_EDITOR_CHECK(app->document().scene().descriptor().objects.size() == 2);
    CUE_EDITOR_CHECK(app->redo().has_value() && app->document().selected_object_id() == second);
    CUE_EDITOR_CHECK(editor_object(*app, second).mesh->assetId == editor_object(*app, first).mesh->assetId);

    ScriptDescriptor script;
    script.instanceId = "3ce1feb2-e711-4ca3-9698-2b32e0d9637c";
    script.typeId = "test.Move";
    CUE_EDITOR_CHECK(app->set_scripts(first, {script}).has_value());
    constexpr std::string_view firstMaterial = "7a8a6b31-5959-41d5-854a-63af0ecd8ad7";
    constexpr std::string_view secondMaterial = "69e22ae3-653c-4fa3-a6ea-d177f1397628";
    // Material の初回割り当ては Scene の Version を進め、Undo で元に戻す
    CUE_EDITOR_CHECK(!app->set_material(first, "missing-id").has_value());
    CUE_EDITOR_CHECK(app->set_material(first, firstMaterial).has_value());
    CUE_EDITOR_CHECK(app->document().scene().descriptor().formatVersion == 3);
    CUE_EDITOR_CHECK(app->undo().has_value() && app->document().scene().descriptor().formatVersion == 2 &&
                     !editor_object(*app, first).material);
    CUE_EDITOR_CHECK(app->redo().has_value() && app->set_material(second, secondMaterial).has_value());
    auto materialPreview = app->preview_snapshot();
    CUE_EDITOR_CHECK(materialPreview.has_value() && materialPreview.try_value()->objects.size() == 2 &&
                     materialPreview.try_value()->objects[0].materialId == firstMaterial &&
                     materialPreview.try_value()->objects[1].materialId == secondMaterial);
    EditorMemoryFiles files;
    const auto saveFile = editor_value(Path::create("/Content/Scenes/Remove.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, saveFile).has_value());
    const auto beforeDelete = files.entries[saveFile.utf8()].text;
    auto reopened = Scene::load(files, saveFile);
    CUE_EDITOR_CHECK(reopened.has_value() && reopened.try_value()->descriptor().objects[1].material &&
                     reopened.try_value()->descriptor().objects[1].material->assetId == firstMaterial &&
                     reopened.try_value()->descriptor().objects[2].material &&
                     reopened.try_value()->descriptor().objects[2].material->assetId == secondMaterial);
    const auto cameraId = app->document().scene().descriptor().objects.front().objectId;
    // 編集用 View は実行時の Main Camera が存在しなくても操作できる
    CUE_EDITOR_CHECK(app->delete_object(cameraId).has_value());
    CUE_EDITOR_CHECK(app->undo().has_value());
    const auto deleteRevision = app->document().revision();
    const auto deleteInstance = app->preview_instance();
    failWorld = true;
    CUE_EDITOR_CHECK(!app->delete_object(first).has_value());
    failWorld = false;
    CUE_EDITOR_CHECK(!app->delete_object("missing").has_value());
    CUE_EDITOR_CHECK(app->document().revision() == deleteRevision && app->preview_instance() == deleteInstance &&
                     app->document().selected_object_id() == second && !app->document().is_dirty());

    // 右クリック対象が未選択でも削除し、Undo で元の順序と設定を戻す
    CUE_EDITOR_CHECK(app->delete_object(first).has_value() && app->document().selected_object_id() == second);
    CUE_EDITOR_CHECK(app->document().is_dirty() && app->document().scene().descriptor().objects.size() == 2);
    CUE_EDITOR_CHECK(!app->read_preview_transform(first).has_value());
    CUE_EDITOR_CHECK(app->undo().has_value() && !app->document().is_dirty());
    CUE_EDITOR_CHECK(editor_value(app->document().scene().serialize()) == beforeDelete);
    CUE_EDITOR_CHECK(app->read_preview_transform(first).has_value());
    CUE_EDITOR_CHECK(app->redo().has_value() && app->document().scene().descriptor().objects.size() == 2);
    CUE_EDITOR_CHECK(app->delete_object(second).has_value() && app->document().selected_object_id().empty());
    CUE_EDITOR_CHECK(app->undo().has_value() && app->document().selected_object_id() == second);

    bool rejected = false;
    std::thread worker(
        [&]()
        {
            auto result = app->add_cube();
            rejected = !result.has_value() && result.try_error()->category == ErrorCategory::WrongThread &&
                       !app->has_preview() && !app->preview_instance() &&
                       !app->read_preview_transform(first).has_value() && !app->preview_snapshot().has_value();
        });
    worker.join();
    CUE_EDITOR_CHECK(rejected);
    CUE_EDITOR_CHECK(app->shutdown().has_value() && app->shutdown().has_value());
    CUE_EDITOR_CHECK(!app->has_preview() && !app->add_cube().has_value() &&
                     !app->read_preview_transform(first).has_value() && !app->preview_snapshot().has_value());

    // 入力サービスの欠損と不正な UUID を拒否する。編集用 World は Camera 未配置でも開ける
    CUE_EDITOR_CHECK(!EditorApplication::create(std::nullopt).has_value());
    auto invalidConfig = editor_config(ids);
    invalidConfig.generateId = []() { return Result<std::string>::success("not-a-uuid"); };
    CUE_EDITOR_CHECK(!EditorApplication::create(std::nullopt, std::move(invalidConfig)).has_value());
    auto descriptor = app->document().scene().descriptor();
    descriptor.objects.erase(descriptor.objects.begin());
    auto noCamera = Scene::create(std::move(descriptor));
    CUE_EDITOR_CHECK(noCamera.has_value());
    auto cameraLess = EditorApplication::create(noCamera.take_value(), editor_config(ids));
    CUE_EDITOR_CHECK(cameraLess.has_value());
    auto noCameraPreview = (*cameraLess.try_value())->preview_snapshot();
    CUE_EDITOR_CHECK(noCameraPreview.has_value() && !noCameraPreview.try_value()->camera &&
                     !noCameraPreview.try_value()->objects.empty());
    return 0;
}

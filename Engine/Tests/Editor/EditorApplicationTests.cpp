#include <Editor/EditorApplication.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "EditorTestSupport.h"

#include <Assets/EffectAsset.h>
#include <Foundation/CpuMemory.h>
#include <Scene/Prefab.h>
#include <SceneRuntime/NavigationBake.h>

#ifdef _WIN32
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/Windows/WindowsFileSystem.h>
#endif

#define CUE_EDITOR_CHECK(...)                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Editor test line %d: %s\n", __LINE__, #__VA_ARGS__);                                 \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 同じ定義を二体に割り当て、共有編集と独立コピーの履歴を区別する
static int test_shared_animation_edit()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto first = "b9f15a48-8fbb-473a-85c0-149de1923301";
    constexpr auto second = "b9f15a48-8fbb-473a-85c0-149de1923302";
    SceneDescriptor scene;
    scene.sceneId = "b9f15a48-8fbb-473a-85c0-149de1923300";
    scene.name = "Shared";
    for (const auto *id : {first, second})
    {
        auto &object = scene.objects.emplace_back(id, "Character");
        object.mesh.emplace();
        object.mesh->assetId = "b9f15a48-8fbb-473a-85c0-149de1923303";
    }
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(editor_value(Scene::create(std::move(scene))),
                                                       editor_config(ids)));
    auto definition = std::make_shared<AnimationController>();
    definition->name = "Shared";
    definition->states.push_back({"Idle"});
    CUE_EDITOR_CHECK(app->set_animation_controller(first, definition).has_value());
    const auto original = editor_object(*app, first).mesh->controller;
    CUE_EDITOR_CHECK(original && !original->id.empty());
    CUE_EDITOR_CHECK(app->set_animation_controller(second, original).has_value());
    auto edit = std::make_shared<AnimationController>(*original);
    edit->states[0].speed = 2.0f;
    CUE_EDITOR_CHECK(app->set_animation_controller(first, edit).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, second).mesh->controller->states[0].speed == 2.0f);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, second).mesh->controller->states[0].speed == 1.0f);
    CUE_EDITOR_CHECK(app->redo().has_value());
    EditorMemoryFiles files;
    const auto file = editor_value(Path::create("/Content/Scenes/Shared.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, file).has_value() && app->open_scene(files, file).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, first).mesh->controller == editor_object(*app, second).mesh->controller);
    CUE_EDITOR_CHECK(app->set_animation_controller(second, definition).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, second).mesh->controller->id != original->id);
    CUE_EDITOR_CHECK(app->set_animation_controller(first, nullptr).has_value() && !editor_object(*app, first).mesh->controller);
    CUE_EDITOR_CHECK(editor_object(*app, second).mesh->controller);
    return 0;
}

/// @brief Editor の確定履歴と保存ファイルからタイルを再利用できることを確認する
static int test_navigation_bake()
{
    using namespace cue;
    using namespace cue::tests;
    SceneDescriptor scene;
    scene.sceneId = "b9f15a48-8fbb-473a-85c0-149de1923200";
    scene.name = "Bake";
    auto &floor = scene.objects.emplace_back("b9f15a48-8fbb-473a-85c0-149de1923201", "Floor");
    floor.navigation.emplace();
    floor.navigation->halfExtents = {5.0f, 0.125f, 5.0f};
    floor.navigation->connectionGroup = 4000000001u;
    auto &door = scene.objects.emplace_back("b9f15a48-8fbb-473a-85c0-149de1923202", "Door");
    door.navigation.emplace();
    door.navigation->role = NavigationRole::Link;
    door.navigation->connectionGroup = 4000000001u;
    door.navigation->linkKind = NavigationLinkKind::Door;
    door.navigation->destination = {3.0f, 0.25f, 0.0f};
    door.navigation->isEnabled = false;
    door.navigation->bidirectional = false;
    const auto settings = door.navigation;
    const auto profile = navigation_bake_profile(scene);
    auto geometry = collect_navigation_geometry(scene, profile.connectionGroup);
    auto bake = bake_scene_navigation(scene);
    CUE_EDITOR_CHECK(geometry.has_value() && bake.has_value() && !bake.try_value()->empty());
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(editor_value(Scene::create(std::move(scene))),
                                                       editor_config(ids)));
    CUE_EDITOR_CHECK(app->set_navigation_bake(*bake.try_value()).has_value());
    CUE_EDITOR_CHECK(app->undo().has_value() && app->document().scene().descriptor().navigationBake.empty());
    CUE_EDITOR_CHECK(app->redo().has_value());
    EditorMemoryFiles files;
    const auto file = editor_value(Path::create("/Content/Scenes/Baked.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, file).has_value() && app->open_scene(files, file).has_value());
    const auto &result = app->document().scene().descriptor();
    CUE_EDITOR_CHECK(result.navigationBake == *bake.try_value() && result.objects.back().navigation == settings);
    auto restored = Navigation::from_bake(result.navigationBake, *geometry.try_value(), profile);
    CUE_EDITOR_CHECK(restored.has_value() && (*restored.try_value())->rebuilt_tiles() == 0);
    CUE_EDITOR_CHECK(app->set_navigation_bake({}).has_value());
    CUE_EDITOR_CHECK(app->document().scene().descriptor().navigationBake.empty());
    return 0;
}

/// @brief Inspector での追加・編集・取り消しと Scene v24 への保存を検査する
static int test_navigation_authoring()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto id = "b9f15a48-8fbb-473a-85c0-149de19231f9";
    SceneDescriptor descriptor;
    descriptor.sceneId = "b9f15a48-8fbb-473a-85c0-149de19231f8";
    descriptor.name = "Navigation";
    descriptor.objects.push_back({id, "Agent"});
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(editor_value(Scene::create(std::move(descriptor))),
                                                       editor_config(ids)));
    CUE_EDITOR_CHECK(app->add_component(id, EditorComponentKind::Navigation).has_value());
    NavigationSettings settings;
    settings.role = NavigationRole::Agent;
    settings.destination = {5, 0, -1};
    settings.moveOnStart = true;
    settings.radius = 0.6f;
    CUE_EDITOR_CHECK(app->set_component_values(id, settings).has_value());
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, id).navigation == NavigationSettings{});
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, id).navigation == settings);
    auto invalid = settings;
    invalid.maxStep = settings.height;
    CUE_EDITOR_CHECK(!app->set_component_values(id, invalid).has_value());
    EditorMemoryFiles files;
    const auto file = editor_value(Path::create("/Content/Scenes/Agent.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, file).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, file).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, id).navigation == settings);
    CUE_EDITOR_CHECK(app->remove_component(id, EditorComponentKind::Navigation).has_value());
    CUE_EDITOR_CHECK(!editor_object(*app, id).navigation);
    return 0;
}

/// @brief 参照を切る編集を診断付きで拒否し、直前の有効な定義と履歴を維持する
static int test_timeline_references()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto route = editor_value(app->add_cube());
    const auto target = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->add_component(route, EditorComponentKind::Spline).has_value());
    auto spline = default_editor_spline();
    spline.motion.markers = {{"入口", 0.5f}};
    CUE_EDITOR_CHECK(app->set_component_values(route, spline).has_value());
    auto descriptor = app->document().scene().descriptor();
    const TimelineEvent event{"33200000-0000-4000-8000-000000000003", "通知", TimelineEventKind::Signal, 0, 0, "入口"};
    const TimelineTrack track{"33200000-0000-4000-8000-000000000002", "編隊", target, {event}};
    descriptor.timelines = {
        {"33200000-0000-4000-8000-000000000001", "進行", TimelineClock::Distance, 1, route, {track}}};
    const auto file = editor_value(Path::create("/Content/Scenes/Sequence.cuescene"));
    EditorMemoryFiles files;
    files.entries[file.utf8()].text = editor_value(editor_value(Scene::create(descriptor)).serialize());
    CUE_EDITOR_CHECK(app->open_scene(files, file).has_value());
    CUE_EDITOR_CHECK(app->rename_object(target, "Renamed").has_value());
    const auto revision = app->document().revision();
    spline.motion.markers.clear();
    auto removed = app->set_component_values(route, spline);
    CUE_EDITOR_CHECK(!removed.has_value() && removed.try_error()->operation.find(event.id) != std::string::npos &&
                     removed.try_error()->operation.find("入口") != std::string::npos);
    removed = app->delete_object(target);
    CUE_EDITOR_CHECK(!removed.has_value() && removed.try_error()->operation.find(track.id) != std::string::npos);
    CUE_EDITOR_CHECK(app->document().revision() == revision && app->undo().has_value() && app->redo().has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, file).has_value() && app->open_scene(files, file).has_value());
    CUE_EDITOR_CHECK(app->document().scene().descriptor().timelines == descriptor.timelines &&
                     editor_object(*app, target).name == "Renamed");
    return 0;
}

/// @brief 編集順と ID を対象名から独立させ、Scene の再読込まで同じ参照を使う
static int test_timeline_authoring()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    bool failWorld = false;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids, &failWorld)));
    const auto route = editor_value(app->add_cube());
    const auto target = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->add_component(route, EditorComponentKind::Spline).has_value());
    auto spline = default_editor_spline();
    spline.motion.markers = {{"入口", 0.5f}};
    CUE_EDITOR_CHECK(app->set_component_values(route, spline).has_value());
    const auto &doc = app->document();
    const auto snapshot = [&] { return doc.scene().descriptor().timelines; };
    const auto edit = [&](SceneTimeline a_definition, bool a_remove = false)
    {
        return app->edit_timeline(
            {doc.scene().descriptor().sceneId, doc.revision(), std::move(a_definition), a_remove});
    };
    const auto original = doc.scene().descriptor().formatVersion;
    const auto selected = std::string(doc.selected_object_id());
    SceneTimeline timeline{{}, "経路", TimelineClock::Distance, 4, route};
    timeline.tracks = {
        {{},
         "通過",
         target,
         {{{}, "準備", TimelineEventKind::Signal, 0.25, 1, "入口"}, {{}, "終了", TimelineEventKind::Signal, 2}}},
        {{}, "通過", route}};
    CUE_EDITOR_CHECK(edit(timeline).has_value() && snapshot().size() == 1);
    const auto before = snapshot();
    CUE_EDITOR_CHECK(!before[0].id.empty() && !before[0].tracks[0].id.empty() &&
                     !before[0].tracks[0].events[1].id.empty());
    CUE_EDITOR_CHECK(app->undo().has_value() && snapshot().empty() &&
                     doc.scene().descriptor().formatVersion == original);
    CUE_EDITOR_CHECK(app->redo().has_value() && snapshot() == before);
    const auto revision = doc.revision();
    timeline = before[0];
    std::swap(timeline.tracks[0], timeline.tracks[1]);
    auto &events = timeline.tracks[1].events;
    std::swap(events[0], events[1]);
    events[1].start = 1.5;
    CUE_EDITOR_CHECK(edit(timeline).has_value() && doc.selected_object_id() == selected);
    const auto after = snapshot();
    CUE_EDITOR_CHECK(after.front() == timeline);
    CUE_EDITOR_CHECK(!app->edit_timeline({doc.scene().descriptor().sceneId, revision, before[0]}).has_value());
    auto invalid = timeline;
    invalid.tracks[1].targetId = timeline.id;
    CUE_EDITOR_CHECK(!edit(invalid).has_value());
    invalid = timeline;
    invalid.length = 1;
    CUE_EDITOR_CHECK(!edit(invalid).has_value());
    failWorld = true;
    CUE_EDITOR_CHECK(!edit(timeline, true).has_value() && snapshot() == after);
    failWorld = false;
    CUE_EDITOR_CHECK(app->undo().has_value() && snapshot() == before && app->redo().has_value() && snapshot() == after);
    events.pop_back();
    CUE_EDITOR_CHECK(edit(timeline).has_value() && snapshot().front().tracks[1].events.size() == 1);
    CUE_EDITOR_CHECK(app->undo().has_value() && snapshot() == after);
    CUE_EDITOR_CHECK(edit({{}, "秒", TimelineClock::Seconds, 10}).has_value());
    const auto both = snapshot();
    CUE_EDITOR_CHECK(edit(timeline, true).has_value() && snapshot().front() == both[1]);
    CUE_EDITOR_CHECK(app->undo().has_value() && snapshot() == both);
    EditorMemoryFiles files;
    const auto file = editor_value(Path::create("/Content/Scenes/Timeline.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, file).has_value() && app->open_scene(files, file).has_value());
    CUE_EDITOR_CHECK(app->document().scene().descriptor().timelines == both && !app->document().is_dirty());
    return 0;
}

/// @brief 編集した経路を Scene と Prefab へ個別に保存し、再読込後の接線と補間方法も比較する
static int test_spline_authoring()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto config = editor_config(ids);
#ifdef _WIN32
    auto storage = editor_value(create_windows_file_system());
    auto &files = *storage;
    const auto name = "SplineTest-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    config.contentRoot = editor_value(editor_value(files.executable_directory()).join(name));
    CUE_EDITOR_CHECK(files.create_directories(*config.contentRoot).has_value());
#else
    EditorMemoryFiles files;
#endif
    const auto scene = editor_value(config.contentRoot->join("Rail.cuescene"));
    const auto prefab = editor_value(config.contentRoot->join("Rail.cueprefab"));
    auto app = editor_value(EditorApplication::create(std::nullopt, std::move(config)));
    const auto id = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->add_component(id, EditorComponentKind::Spline).has_value());
    CUE_EDITOR_CHECK(!app->add_component(id, EditorComponentKind::Spline).has_value());
    auto path = default_editor_spline();
    path.isClosed = true;
    path.points.front().speed = 2.5f;
    path.motion = {true, {{"入口", 0}, {"折返し", 2.25f}}};
    path.points.push_back({{2, 1, -4}, {1, 0, -2}, {0, 1, 2}, math::SplineInterpolation::Bezier});
    path.points[1].interpolation = math::SplineInterpolation::Linear;
    CUE_EDITOR_CHECK(app->set_component_values(id, path).has_value());
    auto invalid = path;
    invalid.points.resize(1);
    CUE_EDITOR_CHECK(!app->set_component_values(id, invalid).has_value());
    invalid = path;
    invalid.points.front().inTangent.z = std::numeric_limits<float>::infinity();
    CUE_EDITOR_CHECK(!app->set_component_values(id, invalid).has_value());
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, id).spline == default_editor_spline());
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, id).spline == path);
    const auto cameraId = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->reparent_object(cameraId, id).has_value());
    CUE_EDITOR_CHECK(app->add_component(cameraId, EditorComponentKind::Camera).has_value());
    SceneCameraDescriptor camera;
    camera.rail = SceneCameraRail{id, id, {0.75f, 1.5f, {0, 2, 0}, true, -10}};
    CUE_EDITOR_CHECK(app->set_component_values(cameraId, camera).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, scene).has_value());
    CUE_EDITOR_CHECK(app->create_prefab(files, prefab, id).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, prefab).has_value() && editor_object(*app, id).spline == path);
    auto edited = path;
    edited.isClosed = false;
    edited.motion.loop = false;
    edited.motion.markers.back().distance = 1.75f;
    edited.points[0].outTangent = {2, 0.75f, -1.25f};
    CUE_EDITOR_CHECK(app->set_component_values(id, edited).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, prefab).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, scene).has_value() && editor_object(*app, id).spline == path);
    CUE_EDITOR_CHECK(editor_object(*app, cameraId).camera == camera);
    // 配置したカメラが元の Scene 内の経路を参照し続けないことを確認する
    CUE_EDITOR_CHECK(app->place_prefab(files, prefab).has_value());
    const auto &placed = app->document().scene().descriptor().objects;
    CUE_EDITOR_CHECK(placed.back().camera && placed.back().camera->rail && placed.back().parentObjectId &&
                     placed.back().camera->rail->splineId != id &&
                     placed.back().camera->rail->splineId == *placed.back().parentObjectId &&
                     placed.back().camera->rail->lookAtId == *placed.back().parentObjectId);
    CUE_EDITOR_CHECK(app->undo().has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, prefab).has_value() && editor_object(*app, id).spline == edited);
    CUE_EDITOR_CHECK(editor_object(*app, cameraId).camera == camera);
    CUE_EDITOR_CHECK(app->remove_component(id, EditorComponentKind::Spline).has_value());
    CUE_EDITOR_CHECK(!editor_object(*app, id).spline && app->undo().has_value());
    CUE_EDITOR_CHECK(editor_object(*app, id).spline == edited && !app->document().is_dirty());
#ifdef _WIN32
    CUE_EDITOR_CHECK(files.remove(scene).has_value() && files.remove(prefab).has_value());
    CUE_EDITOR_CHECK(files.remove(scene.parent()).has_value());
#endif
    return 0;
}

/// @brief UI Editor の 1 回の配置が 1 履歴になり、親と編集値を Scene へ保存できることを確認する
static int test_game_ui_authoring()
{
    using namespace cue;
    using namespace cue::tests;
    SceneDescriptor descriptor;
    descriptor.sceneId = "10000000-0000-4000-8000-000000000003";
    descriptor.name = "HUD";
    auto scene = Scene::create(std::move(descriptor));
    CUE_EDITOR_CHECK(scene.has_value());
    unsigned ids = 0;
    auto created = EditorApplication::create(scene.take_value(), editor_config(ids));
    CUE_EDITOR_CHECK(created.has_value());
    auto app = created.take_value();

    GameUiElement canvas;
    canvas.kind = GameUiElementKind::Canvas;
    canvas.size = {1, 1};
    const auto root = app->add_game_ui("Canvas", canvas);
    CUE_EDITOR_CHECK(root.has_value());
    GameUiElement button;
    button.kind = GameUiElementKind::Button;
    button.text = "装備";
    button.anchor = {0.5f, 0.5f};
    button.size = {0.25f, 0.125f};
    const auto added = app->add_game_ui("Button", button, *root.try_value());
    CUE_EDITOR_CHECK(added.has_value());
    CUE_EDITOR_CHECK(app->document().selected_object_id() == *added.try_value());
    CUE_EDITOR_CHECK(app->undo().has_value() && app->document().scene().descriptor().objects.size() == 1);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, *added.try_value()).gameUi == button);
    button.offset = {0.1f, -0.125f};
    CUE_EDITOR_CHECK(app->set_component_values(*added.try_value(), button).has_value());
    EditorMemoryFiles files;
    const auto file = editor_value(Path::create("/Content/Scenes/Hud.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, file).has_value());
    auto loaded = Scene::load(files, file);
    CUE_EDITOR_CHECK(loaded.has_value());
    const auto &objects = loaded.try_value()->descriptor().objects;
    CUE_EDITOR_CHECK(objects.size() == 2 && objects[0].gameUi == canvas && objects[1].gameUi == button &&
                     objects[1].parentObjectId == *root.try_value());
    return 0;
}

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

    constexpr std::string_view effectId = "a233b579-d6fa-488f-9019-6fdd1add4e6e";
    CUE_EDITOR_CHECK(app->add_component(meshId, EditorComponentKind::Effect).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, meshId).effect &&
                     editor_object(*app, meshId).effect->effectAssetId.empty());
    const SceneEffectDescriptor effect{std::string(effectId), true};
    CUE_EDITOR_CHECK(app->set_component_values(meshId, effect).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, meshId).effect == effect);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, meshId).effect &&
                     editor_object(*app, meshId).effect->effectAssetId.empty());
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, meshId).effect == effect);
    const std::array emitters{EffectEmitterDesc{}, EffectEmitterDesc{}};
    const auto resolve = [&](std::string_view a_id) -> Result<std::span<const EffectEmitterDesc>>
    {
        using emittersResult = Result<std::span<const EffectEmitterDesc>>;
        if (a_id != effectId)
        {
            return emittersResult::failure({ErrorCategory::InvalidArgument, "EditorTest.effect"});
        }
        return emittersResult::success(emitters);
    };
    preview = app->preview_snapshot(false, EditorPreviewCamera::FirstActive, resolve);
    CUE_EDITOR_CHECK(preview.has_value() && preview.try_value()->effectEmitters.size() == 2);
    CUE_EDITOR_CHECK(app->save_scene(files, file).has_value());
    loaded = Scene::load(files, file);
    CUE_EDITOR_CHECK(loaded.has_value() && loaded.try_value()->descriptor().objects[1].effect == effect);
    CUE_EDITOR_CHECK(app->remove_component(meshId, EditorComponentKind::Effect).has_value());
    CUE_EDITOR_CHECK(!editor_object(*app, meshId).effect);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, meshId).effect == effect);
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

/// @brief Collider と剛体の一括削除を含む編集と Undo で形状および剛体が復元されることを確認する
static int test_physics_components()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto objectId = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(!app->add_component(objectId, EditorComponentKind::RigidBody).has_value());
    CUE_EDITOR_CHECK(app->add_component(objectId, EditorComponentKind::Collider).has_value());
    SceneColliderDescriptor collider;
    collider.shape = SceneColliderShape::Sphere;
    collider.radius = 2.0f;
    collider.isTrigger = true;
    CUE_EDITOR_CHECK(app->set_component_values(objectId, collider).has_value());
    const auto revision = app->document().revision();
    auto invalid = collider;
    invalid.radius = -0.5f;
    CUE_EDITOR_CHECK(!app->set_component_values(objectId, invalid).has_value() &&
                     app->document().revision() == revision);
    invalid.radius = 0.00001f;
    const auto tiny = app->set_component_values(objectId, invalid);
    CUE_EDITOR_CHECK(!tiny.has_value() && tiny.try_error()->operation.starts_with("Scene.collider.radius") &&
                     app->document().revision() == revision && editor_object(*app, objectId).collider == collider);
    const auto parent = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->reparent_object(objectId, parent).has_value());
    collider.radius = 0.0001f;
    CUE_EDITOR_CHECK(app->set_component_values(objectId, collider).has_value());
    const auto beforeScale = app->document().revision();
    auto scaled = *editor_object(*app, parent).transform;
    scaled.scale = {0.5f, 0.5f, 0.5f};
    const auto rejected = app->set_transform(parent, scaled);
    CUE_EDITOR_CHECK(!rejected.has_value() && rejected.try_error()->operation.starts_with("Scene.collider.radius") &&
                     app->document().revision() == beforeScale && editor_object(*app, parent).transform->scale.x == 1);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).collider->radius == 2.0f);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, objectId).collider == collider);
    CUE_EDITOR_CHECK(app->add_component(objectId, EditorComponentKind::RigidBody).has_value());
    const SceneRigidBodyDescriptor body{SceneRigidBodyMotion::Kinematic, 3.0f, false};
    CUE_EDITOR_CHECK(app->set_component_values(objectId, body).has_value());
    CUE_EDITOR_CHECK(app->remove_component(objectId, EditorComponentKind::Collider).has_value());
    CUE_EDITOR_CHECK(!editor_object(*app, objectId).collider && !editor_object(*app, objectId).rigidBody);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).collider == collider &&
                     editor_object(*app, objectId).rigidBody == body);
    CUE_EDITOR_CHECK(app->redo().has_value() && !editor_object(*app, objectId).collider &&
                     !editor_object(*app, objectId).rigidBody);
    return 0;
}

/// @brief SkyBox 割り当ての取消・再適用・保存と失敗時の履歴保全を検証する
static int test_scene_skybox()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const SceneSkyboxDescriptor skybox{"d2df3714-e31d-4b90-b779-b39c23f550cb", 1.25f, 0.5f};
    const auto originalVersion = app->document().scene().descriptor().formatVersion;
    CUE_EDITOR_CHECK(app->set_skybox(skybox).has_value() && app->document().can_undo());
    CUE_EDITOR_CHECK(app->document().scene().descriptor().skybox == skybox);
    const auto revision = app->document().revision();
    CUE_EDITOR_CHECK(app->set_skybox(skybox).has_value() && app->document().revision() == revision);

    auto invalid = skybox;
    invalid.intensity = -1.0f;
    CUE_EDITOR_CHECK(!app->set_skybox(invalid).has_value() && app->document().revision() == revision &&
                     app->document().scene().descriptor().skybox == skybox);
    CUE_EDITOR_CHECK(app->undo().has_value() && !app->document().scene().descriptor().skybox &&
                     app->document().scene().descriptor().formatVersion == originalVersion);
    CUE_EDITOR_CHECK(app->redo().has_value() && app->document().scene().descriptor().skybox == skybox);

    EditorMemoryFiles files;
    const auto path = editor_value(Path::create("/Content/Scenes/Skybox.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, path).has_value() && !app->document().is_dirty());
    CUE_EDITOR_CHECK(app->set_skybox(std::nullopt).has_value() && app->document().is_dirty());
    CUE_EDITOR_CHECK(app->open_scene(files, path).has_value() && !app->document().is_dirty() &&
                     app->document().scene().descriptor().skybox == skybox);
    return 0;
}

/// @brief 照明設定と点光源の影担当の変更・取消・保存を Editor から検証する
static int test_scene_lighting()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto objectId = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->add_component(objectId, EditorComponentKind::PointLight).has_value());
    const ScenePointLightDescriptor point{{1.0f, 0.45f, 0.2f}, 3.0f, 6.0f};
    const SceneAmbientLightDescriptor ambient{{0.8f, 0.9f, 1.0f}, 0.35f};
    CUE_EDITOR_CHECK(app->set_component_values(objectId, point).has_value());
    CUE_EDITOR_CHECK(app->set_ambient_light(ambient).has_value());
    const auto revision = app->document().revision();
    CUE_EDITOR_CHECK(app->set_ambient_light(ambient).has_value() && app->document().revision() == revision);
    auto invalid = point;
    invalid.range = 0.0f;
    CUE_EDITOR_CHECK(!app->set_component_values(objectId, invalid).has_value() &&
                     app->document().revision() == revision);
    CUE_EDITOR_CHECK(app->undo().has_value() && !app->document().scene().descriptor().ambientLight);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).pointLight == ScenePointLightDescriptor{});
    CUE_EDITOR_CHECK(app->redo().has_value() && app->redo().has_value());
    CUE_EDITOR_CHECK(app->remove_component(objectId, EditorComponentKind::PointLight).has_value() &&
                     !editor_object(*app, objectId).pointLight);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).pointLight == point);

    EditorMemoryFiles files;
    AudioMixerSettings mixer{{0.7f, 0.8f, 0.5f}, {false, true, false}, false, true};
    CUE_EDITOR_CHECK(app->set_audio_mixer(mixer).has_value());
    CUE_EDITOR_CHECK(app->undo().has_value() && app->document().scene().descriptor().audioMixer == AudioMixerSettings{});
    CUE_EDITOR_CHECK(app->redo().has_value() && app->document().scene().descriptor().audioMixer == mixer);
    auto invalidMixer = mixer;
    invalidMixer.bgmToSfx = true;
    CUE_EDITOR_CHECK(!app->set_audio_mixer(invalidMixer).has_value());
    const auto sceneFile = editor_value(Path::create("/Content/Scenes/Lighting.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, sceneFile).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, sceneFile).has_value() && !app->document().is_dirty());
    CUE_EDITOR_CHECK(editor_object(*app, objectId).pointLight == point);
    CUE_EDITOR_CHECK(app->document().scene().descriptor().ambientLight == ambient);
    CUE_EDITOR_CHECK(app->document().scene().descriptor().audioMixer == mixer);

    // Game View の Camera が未選択でも Scene View で使う照明は取り出せる
    auto snapshot = app->preview_snapshot(false, EditorPreviewCamera::GameView);
    CUE_EDITOR_CHECK(snapshot.has_value() && !snapshot.try_value()->camera && snapshot.try_value()->ambientLight &&
                     snapshot.try_value()->ambientLight->intensity == ambient.intensity &&
                     snapshot.try_value()->pointLights.size() == 1 &&
                     snapshot.try_value()->pointLights.front().color == point.color);

    const auto secondId = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->add_component(secondId, EditorComponentKind::PointLight).has_value());
    CUE_EDITOR_CHECK(app->add_component(objectId, EditorComponentKind::DirectionalLight).has_value());
    CUE_EDITOR_CHECK(app->add_component(objectId, EditorComponentKind::SpotLight).has_value());
    const SceneDirectionalLightDescriptor sun{{1.0f, 1.0f, 1.0f}, 1.0f, true};
    const SceneSpotLightDescriptor spot{{0.2f, 0.4f, 1.0f}, 1.0f, 5.0f, 15.0f, 30.0f, true};
    const ScenePointLightDescriptor firstShadow{point.color, point.intensity, point.range, true};
    const ScenePointLightDescriptor secondShadow{{0.1f, 0.6f, 0.4f}, 2.0f, 8.0f, true};
    CUE_EDITOR_CHECK(app->set_component_values(objectId, sun).has_value());
    CUE_EDITOR_CHECK(app->set_component_values(objectId, spot).has_value());
    CUE_EDITOR_CHECK(app->set_component_values(objectId, firstShadow).has_value());

    // 失敗時は履歴を保ち、成功時も編集していない光源の影を維持する
    auto invalidShadow = secondShadow;
    invalidShadow.range = 0.0f;
    const auto shadowRevision = app->document().revision();
    CUE_EDITOR_CHECK(!app->set_component_values(secondId, invalidShadow).has_value() &&
                     app->document().revision() == shadowRevision &&
                     editor_object(*app, objectId).pointLight == firstShadow);
    CUE_EDITOR_CHECK(app->set_component_values(secondId, secondShadow).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, objectId).pointLight == firstShadow &&
                     editor_object(*app, secondId).pointLight == secondShadow);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).pointLight == firstShadow &&
                     !editor_object(*app, secondId).pointLight->castsShadow);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, objectId).pointLight == firstShadow &&
                     editor_object(*app, secondId).pointLight == secondShadow);
    CUE_EDITOR_CHECK(app->save_scene(files, sceneFile).has_value() && app->open_scene(files, sceneFile).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, objectId).pointLight == firstShadow &&
                     editor_object(*app, secondId).pointLight == secondShadow &&
                     editor_object(*app, objectId).directionalLight == sun &&
                     editor_object(*app, objectId).spotLight == spot);
    snapshot = app->preview_snapshot(false, EditorPreviewCamera::GameView);
    CUE_EDITOR_CHECK(snapshot.has_value() && snapshot.try_value()->pointLights.size() == 2);
    for (const auto &light : snapshot.try_value()->pointLights)
    {
        CUE_EDITOR_CHECK(light.castsShadow == 1u);
    }
    return 0;
}

/// @brief 平行光源の影を個別に Undo / Redo し、保存後も両方を維持する
static int test_directional_shadow_caster()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto firstId = editor_value(app->add_cube());
    const auto secondId = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->add_component(firstId, EditorComponentKind::DirectionalLight).has_value());
    CUE_EDITOR_CHECK(app->add_component(secondId, EditorComponentKind::DirectionalLight).has_value());
    const SceneDirectionalLightDescriptor first{{1.0f, 0.4f, 0.2f}, 1.0f, true};
    const SceneDirectionalLightDescriptor second{{0.2f, 0.5f, 1.0f}, 2.0f, true};
    CUE_EDITOR_CHECK(app->set_component_values(firstId, first).has_value());
    CUE_EDITOR_CHECK(app->set_component_values(secondId, second).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, firstId).directionalLight == first &&
                     editor_object(*app, secondId).directionalLight == second);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, firstId).directionalLight == first &&
                     !editor_object(*app, secondId).directionalLight->castsShadow);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, firstId).directionalLight == first &&
                     editor_object(*app, secondId).directionalLight == second);

    EditorMemoryFiles files;
    const auto sceneFile = editor_value(Path::create("/Content/Scenes/DirectionalShadow.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, sceneFile).has_value() && app->open_scene(files, sceneFile).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, firstId).directionalLight == first &&
                     editor_object(*app, secondId).directionalLight == second);
    auto snapshot = app->preview_snapshot(false, EditorPreviewCamera::GameView);
    CUE_EDITOR_CHECK(snapshot.has_value() && snapshot.try_value()->directionalLights.size() == 2);
    for (const auto &light : snapshot.try_value()->directionalLights)
    {
        CUE_EDITOR_CHECK(light.castsShadow == 1u);
    }
    return 0;
}

/// @brief スポットライトの編集履歴と保存が値を保持し、不正な半角は Preview を壊さない
static int test_spot_light_component()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto objectId = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->add_component(objectId, EditorComponentKind::SpotLight).has_value());
    const SceneSpotLightDescriptor light{{0.2f, 0.5f, 1.0f}, 2.0f, 6.0f, 12.0f, 37.0f};
    CUE_EDITOR_CHECK(app->set_component_values(objectId, light).has_value());
    const auto revision = app->document().revision();
    auto invalid = light;
    invalid.outerAngleDegrees = light.innerAngleDegrees;
    CUE_EDITOR_CHECK(!app->set_component_values(objectId, invalid).has_value());
    CUE_EDITOR_CHECK(app->document().revision() == revision && editor_object(*app, objectId).spotLight == light);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).spotLight == SceneSpotLightDescriptor{});
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, objectId).spotLight == light);
    CUE_EDITOR_CHECK(app->remove_component(objectId, EditorComponentKind::SpotLight).has_value() &&
                     !editor_object(*app, objectId).spotLight);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).spotLight == light);

    EditorMemoryFiles files;
    const auto sceneFile = editor_value(Path::create("/Content/Scenes/SpotLight.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, sceneFile).has_value() && app->open_scene(files, sceneFile).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, objectId).spotLight == light);
    const auto preview = app->preview_snapshot(false, EditorPreviewCamera::GameView);
    CUE_EDITOR_CHECK(preview.has_value() && preview.try_value()->spotLights.size() == 1);
    const auto &packed = preview.try_value()->spotLights.front();
    CUE_EDITOR_CHECK(packed.color == light.color && packed.intensity == light.intensity && packed.range == light.range);
    CUE_EDITOR_CHECK(packed.direction == (math::float3{0, 0, -1}) && packed.cosInnerAngle > packed.cosOuterAngle);
    return 0;
}

/// @brief スポットライトの追加で既存のスポットライトと平行光源の影を解除しない
static int test_spot_shadow_caster()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto firstId = editor_value(app->add_cube());
    const auto secondId = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->add_component(firstId, EditorComponentKind::DirectionalLight).has_value());
    CUE_EDITOR_CHECK(app->add_component(firstId, EditorComponentKind::SpotLight).has_value());
    CUE_EDITOR_CHECK(app->add_component(secondId, EditorComponentKind::SpotLight).has_value());
    const SceneDirectionalLightDescriptor directional{{1.0f, 1.0f, 1.0f}, 1.0f, true};
    const SceneSpotLightDescriptor first{{1.0f, 0.4f, 0.2f}, 1.0f, 5.0f, 15.0f, 30.0f, true};
    const SceneSpotLightDescriptor second{{0.2f, 0.5f, 1.0f}, 2.0f, 6.0f, 12.0f, 37.0f, true};
    CUE_EDITOR_CHECK(app->set_component_values(firstId, directional).has_value());
    CUE_EDITOR_CHECK(app->set_component_values(firstId, first).has_value());

    // 新しい光源が不正な場合は、以前の担当と履歴をそのまま保つ
    auto invalid = second;
    invalid.outerAngleDegrees = invalid.innerAngleDegrees;
    const auto revision = app->document().revision();
    CUE_EDITOR_CHECK(!app->set_component_values(secondId, invalid).has_value());
    CUE_EDITOR_CHECK(app->document().revision() == revision && editor_object(*app, firstId).spotLight == first);

    CUE_EDITOR_CHECK(app->set_component_values(secondId, second).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, firstId).spotLight == first &&
                     editor_object(*app, secondId).spotLight == second &&
                     editor_object(*app, firstId).directionalLight == directional);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, firstId).spotLight == first &&
                     !editor_object(*app, secondId).spotLight->castsShadow &&
                     editor_object(*app, firstId).directionalLight == directional);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, firstId).spotLight == first &&
                     editor_object(*app, secondId).spotLight == second &&
                     editor_object(*app, firstId).directionalLight == directional);

    EditorMemoryFiles files;
    const auto sceneFile = editor_value(Path::create("/Content/Scenes/SpotShadow.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, sceneFile).has_value() && app->open_scene(files, sceneFile).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, firstId).spotLight == first &&
                     editor_object(*app, secondId).spotLight == second &&
                     editor_object(*app, firstId).directionalLight == directional);
    const auto preview = app->preview_snapshot(false, EditorPreviewCamera::GameView);
    CUE_EDITOR_CHECK(preview.has_value() && preview.try_value()->spotLights.size() == 2 &&
                     preview.try_value()->directionalLights.size() == 1 &&
                     preview.try_value()->directionalLights.front().castsShadow == 1u);
    for (const auto &light : preview.try_value()->spotLights)
    {
        CUE_EDITOR_CHECK(light.castsShadow == 1u);
    }
    return 0;
}

/// @brief アニメーションイベントだけを編集した場合も、操作ごとに履歴と保存内容が更新されることを確認する
static int test_animation_marker_edits()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto objectId = editor_value(app->add_mesh_object("Actor", "21f20640-188e-4212-ba01-43431bd4fa9e"));
    auto mesh = *editor_object(*app, objectId).mesh;
    mesh.animation.emplace();
    mesh.locomotion.emplace();
    mesh.locomotion->synchronizeStride = true;
    mesh.locomotion->blendWeights = {1.5f, 0.5f};
    mesh.locomotion->transitions[1] = 0.35f;
    mesh.animationMarkers = {{1, 0.1f, 11}, {2, 0.1f, 12}, {3, 0.2f, 33}};
    CUE_EDITOR_CHECK(app->set_component_values(objectId, mesh).has_value());
    EditorMemoryFiles files;
    const auto file = editor_value(Path::create("/Content/Scenes/Markers.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, file).has_value() && app->open_scene(files, file).has_value());

    /// @brief 再読込で履歴を空にし、次の変更も単独で取り消せることを検証する
    const auto checkEdit = [&]()
    {
        const auto before = editor_object(*app, objectId).mesh->animationMarkers;
        const auto revision = app->document().revision();
        CUE_EDITOR_CHECK(app->set_component_values(objectId, mesh).has_value());
        CUE_EDITOR_CHECK(app->document().is_dirty() && app->document().revision() == revision + 1 &&
                         app->document().can_undo());
        CUE_EDITOR_CHECK(editor_object(*app, objectId).mesh->animationMarkers == mesh.animationMarkers);
        CUE_EDITOR_CHECK(app->set_component_values(objectId, mesh).has_value() &&
                         app->document().revision() == revision + 1);
        CUE_EDITOR_CHECK(app->undo().has_value() && !app->document().is_dirty() && !app->document().can_undo() &&
                         editor_object(*app, objectId).mesh->animationMarkers == before);
        CUE_EDITOR_CHECK(app->redo().has_value() && app->document().is_dirty() &&
                         editor_object(*app, objectId).mesh->animationMarkers == mesh.animationMarkers);
        CUE_EDITOR_CHECK(app->save_scene(files, file).has_value() && !app->document().is_dirty());
        CUE_EDITOR_CHECK(app->open_scene(files, file).has_value());
        const auto &loaded = editor_object(*app, objectId).mesh;
        CUE_EDITOR_CHECK(loaded && loaded->animationMarkers == mesh.animationMarkers &&
                         loaded->animation == mesh.animation && loaded->locomotion == mesh.locomotion);
        return 0;
    };
    mesh.animationMarkers.front().eventId = 44;
    CUE_EDITOR_CHECK(checkEdit() == 0);
    mesh.animationMarkers.front().seconds = 0.25f;
    CUE_EDITOR_CHECK(checkEdit() == 0);
    mesh.animationMarkers.front().clip = 0;
    CUE_EDITOR_CHECK(checkEdit() == 0);
    mesh.animationMarkers.push_back({0, 0.25f, 55});
    CUE_EDITOR_CHECK(checkEdit() == 0);
    std::swap(mesh.animationMarkers.front(), mesh.animationMarkers.back());
    CUE_EDITOR_CHECK(checkEdit() == 0);
    mesh.animationMarkers.clear();
    CUE_EDITOR_CHECK(checkEdit() == 0);

    const auto revision = app->document().revision();
    mesh.animationMarkers.push_back({0, 0.1f, 0});
    CUE_EDITOR_CHECK(!app->set_component_values(objectId, mesh).has_value() &&
                     app->document().revision() == revision && !app->document().is_dirty() &&
                     !app->document().can_undo() && editor_object(*app, objectId).mesh->animationMarkers.empty());
    return 0;
}

/// @brief 音源の割り当て、削除、Undo と Redo が Scene 保存前後で同じ設定を保持する
static int test_audio_source()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto objectId = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->add_component(objectId, EditorComponentKind::AudioSource).has_value());
    CUE_EDITOR_CHECK(!app->add_component(objectId, EditorComponentKind::AudioSource).has_value());
    const SceneAudioSourceDescriptor audio{"46ca2ead-3eac-4676-902f-0f7abad92826", 0.4f, true, false};
    CUE_EDITOR_CHECK(app->set_component_values(objectId, audio).has_value());
    CUE_EDITOR_CHECK(app->undo().has_value() &&
                     editor_object(*app, objectId).audioSource == SceneAudioSourceDescriptor{});
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, objectId).audioSource == audio);
    const auto revision = app->document().revision();
    auto invalid = audio;
    invalid.volume = -0.5f;
    CUE_EDITOR_CHECK(!app->set_component_values(objectId, invalid).has_value() &&
                     app->document().revision() == revision && editor_object(*app, objectId).audioSource == audio);
    CUE_EDITOR_CHECK(app->remove_component(objectId, EditorComponentKind::AudioSource).has_value() &&
                     !editor_object(*app, objectId).audioSource);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, objectId).audioSource == audio);

    EditorMemoryFiles files;
    const auto sceneFile = editor_value(Path::create("/Content/Scenes/Audio.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, sceneFile).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, sceneFile).has_value() && !app->document().is_dirty());
    CUE_EDITOR_CHECK(editor_object(*app, objectId).audioSource == audio);
    return 0;
}

/// @brief Prefab の編集と保存、配置時の参照付替えを同じ Scene 操作の経路で検証する
static int test_prefab_authoring()
{
    using namespace cue;
    using namespace cue::tests;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    EditorMemoryFiles files;
    const auto sceneFile = editor_value(Path::create("/Content/Scenes/Main.cuescene"));
    const auto prefabFile = editor_value(Path::create("/Content/Enemy.cueprefab"));
    const auto root = editor_value(app->add_cube());
    const auto child = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->rename_object(root, "Enemy").has_value());
    CUE_EDITOR_CHECK(app->reparent_object(child, root).has_value());
    CUE_EDITOR_CHECK(app->add_component(root, EditorComponentKind::Collider).has_value());
    ScriptDescriptor script{.instanceId = "d2e2112c-f9c6-48f4-9e08-a85bd890ae22", .typeId = "game.Targeting"};
    script.properties.push_back({.propertyId = "target", .kind = ScriptPropertyKind::Object, .text = child});
    CUE_EDITOR_CHECK(app->set_scripts(root, {script}).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, sceneFile).has_value());
    CUE_EDITOR_CHECK(app->create_prefab(files, prefabFile, root).has_value() && !app->document().is_dirty());
    const auto original = files.entries.at(prefabFile.utf8()).text;
    const auto prefab = Prefab::parse(original);
    CUE_EDITOR_CHECK(prefab.has_value() && prefab.try_value()->objects().descriptor().objects.size() == 2);
    CUE_EDITOR_CHECK(!app->create_prefab(files, prefabFile, root).has_value());
    CUE_EDITOR_CHECK(files.entries.at(prefabFile.utf8()).text == original);

    CUE_EDITOR_CHECK(app->place_prefab(files, prefabFile).has_value());
    const auto &objects = app->document().scene().descriptor().objects;
    const auto &prefabId = prefab.try_value()->objects().descriptor().sceneId;
    CUE_EDITOR_CHECK(objects.size() == 5 && objects[3].name == "Enemy(1)" && objects[3].collider &&
                     objects[3].objectId != root && objects[4].objectId != child &&
                     objects[4].parentObjectId == objects[3].objectId &&
                     objects[3].prefabSourceId == prefabId && !objects[4].prefabSourceId);
    CUE_EDITOR_CHECK(objects[3].scripts[0].instanceId != script.instanceId &&
                     objects[3].scripts[0].properties[0].text == objects[4].objectId);
    const std::string placedId(app->document().selected_object_id());
    CUE_EDITOR_CHECK(app->undo().has_value() && !app->document().is_dirty());
    CUE_EDITOR_CHECK(app->redo().has_value() && app->document().selected_object_id() == placedId &&
                     editor_object(*app, placedId).prefabSourceId == prefabId);
    CUE_EDITOR_CHECK(app->place_prefab(files, prefabFile).has_value());
    CUE_EDITOR_CHECK(app->document().scene().descriptor().objects.size() == 7 &&
                     app->document().selected_object_id() != placedId);
    const std::string secondPlacedId(app->document().selected_object_id());
    auto secondTransform = *editor_object(*app, secondPlacedId).transform;
    secondTransform.position.x = 2.0f;
    CUE_EDITOR_CHECK(app->set_transform(secondPlacedId, secondTransform).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, sceneFile).has_value());
    const auto &sceneText = files.entries.at(sceneFile.utf8()).text;
    CUE_EDITOR_CHECK(sceneText.starts_with("formatVersion=30\n"));
    // 配置元を持つ Scene を旧形式として読めると、対応 Reader の判定と保存形式が食い違う
    auto oldVersion = sceneText;
    oldVersion.replace(0, std::string_view("formatVersion=30").size(), "formatVersion=29");
    CUE_EDITOR_CHECK(!Scene::parse(oldVersion).has_value());

    CUE_EDITOR_CHECK(app->open_scene(files, prefabFile).has_value() && app->document().is_prefab() &&
                     !app->document().is_dirty());
    CUE_EDITOR_CHECK(app->rename_object(root, "Edited Enemy").has_value() &&
                     app->save_scene(files, prefabFile).has_value() && !app->document().is_dirty());
    // 別の Editor が先に更新した Prefab は、開いた時点の古い状態で置き換えない
    const auto latest = files.entries[prefabFile.utf8()].text;
    files.entries[prefabFile.utf8()].text = editor_value(prefab.try_value()->serialize());
    const auto staleSave = app->save_scene(files, prefabFile);
    CUE_EDITOR_CHECK(!staleSave.has_value() && staleSave.try_error()->operation == "Editor.document.external_change");
    files.entries[prefabFile.utf8()].text = latest;
    const auto edited = Prefab::load(files, prefabFile);
    CUE_EDITOR_CHECK(edited.has_value());
    const auto &editedObjects = edited.try_value()->objects().descriptor();
    CUE_EDITOR_CHECK(editedObjects.sceneId == prefab.try_value()->objects().descriptor().sceneId &&
                     editedObjects.objects[0].name == "Edited Enemy");
    CUE_EDITOR_CHECK(app->open_scene(files, sceneFile).has_value() && !app->document().is_prefab() &&
                     editor_object(*app, root).name == "Enemy");
    CUE_EDITOR_CHECK(!editor_object(*app, root).prefabSourceId &&
                     editor_object(*app, placedId).prefabSourceId == prefabId &&
                     editor_object(*app, secondPlacedId).prefabSourceId == prefabId &&
                     editor_object(*app, placedId).transform->position.x == 0.0f &&
                     editor_object(*app, secondPlacedId).transform->position == secondTransform.position);
    return 0;
}

/// @brief 同名の子・同型の Script を含む配置は、名前・順序・配置元ファイルの有無に依存しない
static int test_prefab_links()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto prefabId = "33700000-0000-4000-8000-000000000001";
    constexpr auto rootId = "33700000-0000-4000-8000-000000000002";
    constexpr auto leftId = "33700000-0000-4000-8000-000000000003";
    constexpr auto rightId = "33700000-0000-4000-8000-000000000004";
    ScriptDescriptor first{.instanceId = "33700000-0000-4000-8000-000000000005", .typeId = "game.Aim"};
    first.properties.push_back({.propertyId = "target", .kind = ScriptPropertyKind::Object, .text = leftId});
    auto second = first;
    second.instanceId = "33700000-0000-4000-8000-000000000006";
    second.properties[0].text = rightId;
    SceneObjectDescriptor root{.objectId = rootId, .name = "Ship", .scripts = {first, second}};
    root.collider.emplace();
    SceneObjectDescriptor left{.objectId = leftId, .name = "Gun", .parentObjectId = rootId};
    auto right = left;
    right.objectId = rightId;
    // 別 Object の Script は同じ元 ID を使用できる。親より前の子からも内部参照を解決する
    left.scripts = {second};
    const auto prefab =
        editor_value(Prefab::create({.sceneId = prefabId, .name = "Ship", .objects = {left, root, right}}));
    EditorMemoryFiles files;
    const auto asset = editor_value(Path::create("/Content/Ship.cueprefab"));
    const auto scene = editor_value(Path::create("/Content/Scenes/Main.cuescene"));
    files.entries[asset.utf8()].text = editor_value(prefab.serialize());
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    const auto beforeFirst = ids;
    CUE_EDITOR_CHECK(app->place_prefab(files, asset).has_value());
    const std::string a(app->document().selected_object_id());
    const auto original = editor_object(*app, a).prefabLink;
    CUE_EDITOR_CHECK(original && original->prefabId == prefabId && original->sourceObjectId == rootId &&
                     original->components ==
                         std::vector{PrefabComponentKind::Transform, PrefabComponentKind::Collider});
    CUE_EDITOR_CHECK(app->undo().has_value() && app->redo().has_value() &&
                     editor_object(*app, a).prefabLink == original);

    // 操作の途中で ID 発行が重複しても、配置済みの組に追加せず Scene をそのまま残す
    const auto revision = app->document().revision();
    const auto afterFirst = ids;
    ids = beforeFirst;
    CUE_EDITOR_CHECK(!app->place_prefab(files, asset).has_value() && app->document().revision() == revision);
    ids = afterFirst;
    CUE_EDITOR_CHECK(app->place_prefab(files, asset).has_value());
    const std::string b(app->document().selected_object_id());
    const auto other = editor_object(*app, b).prefabLink;
    CUE_EDITOR_CHECK(other && other->placementId != original->placementId);
    auto scripts = editor_object(*app, a).scripts;
    std::ranges::reverse(scripts);
    CUE_EDITOR_CHECK(app->set_scripts(a, scripts).has_value());
    CUE_EDITOR_CHECK(app->rename_object(a, "Leader").has_value());
    CUE_EDITOR_CHECK(app->add_component(a, EditorComponentKind::PointLight).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, scene).has_value());
    files.entries.erase(asset.utf8());
    CUE_EDITOR_CHECK(app->open_scene(files, scene).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, a).name == "Leader" && editor_object(*app, a).pointLight &&
                     editor_object(*app, a).prefabLink == original && editor_object(*app, b).prefabLink == other);
    for (const auto &id : {a, b})
    {
        const auto &ship = editor_object(*app, id);
        const auto &link = *ship.prefabLink;
        CUE_EDITOR_CHECK(link.scripts.size() == 2 && ship.scripts.size() == 2);
        for (std::size_t i = 0; i < 2; ++i)
        {
            const auto &script = ship.scripts[i];
            const auto sourceIndex = id == a ? 1 - i : i;
            const auto &mapping = link.scripts[sourceIndex];
            CUE_EDITOR_CHECK(mapping.sourceId == root.scripts[sourceIndex].instanceId &&
                             mapping.placedId == script.instanceId && mapping.placedId != mapping.sourceId);
            const auto &gun = editor_object(*app, script.properties[0].text);
            CUE_EDITOR_CHECK(gun.parentObjectId == id && gun.name == "Gun" && !gun.prefabSourceId && gun.prefabLink &&
                             gun.prefabLink->placementId == link.placementId && gun.prefabLink->prefabId == prefabId &&
                             gun.prefabLink->sourceObjectId == root.scripts[sourceIndex].properties[0].text);
            if (sourceIndex == 0)
            {
                CUE_EDITOR_CHECK(gun.scripts.size() == 1 && gun.prefabLink->scripts.size() == 1 &&
                                 gun.prefabLink->scripts[0].sourceId == second.instanceId &&
                                 gun.scripts[0].properties[0].text == ship.scripts[1 - i].properties[0].text);
            }
        }
    }
    CUE_EDITOR_CHECK(app->rename_object(b, "Wing").has_value() && app->save_scene(files, scene).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, scene).has_value() && editor_object(*app, b).name == "Wing" &&
                     editor_object(*app, a).scripts == scripts && editor_object(*app, b).prefabLink == other);
    CUE_EDITOR_CHECK(app->create_prefab(files, asset, a).has_value());
    CUE_EDITOR_CHECK(files.entries.at(asset.utf8()).text.find("prefab.") == std::string::npos);
    return 0;
}

/// @brief 複数 Scene の同じ配置元を明示更新し、ローカルの差分と別 Scene のファイルを保つ
static int test_prefab_update()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto original = "33800000-0000-4000-8000-000000000001";
    constexpr auto barrel = "33800000-0000-4000-8000-000000000002";
    constexpr auto sight = "33800000-0000-4000-8000-000000000003";
    constexpr auto prefabId = "33800000-0000-4000-8000-000000000004";
    ScriptDescriptor aim{.instanceId = "33800000-0000-4000-8000-000000000005", .typeId = "game.Aim"};
    aim.properties = {{"speed", ScriptPropertyKind::Number, 1},
                      {.propertyId = "target", .kind = ScriptPropertyKind::Object, .text = barrel}};
    SceneObjectDescriptor enemy{.objectId = original, .name = "Enemy", .scripts = {aim}};
    enemy.collider.emplace();
    enemy.pointLight.emplace();
    SceneObjectDescriptor gun{.objectId = barrel, .name = "Gun", .parentObjectId = original};
    SceneObjectDescriptor scope{.objectId = sight, .name = "Gun", .parentObjectId = original};
    EditorMemoryFiles files;
    const auto asset = editor_value(Path::create("/Content/Enemy.cueprefab"));
    const auto first = editor_value(Path::create("/Content/Scenes/A.cuescene"));
    const auto second = editor_value(Path::create("/Content/Scenes/B.cuescene"));
    const auto publish = [&](std::vector<SceneObjectDescriptor> a_objects)
    {
        auto prefab =
            editor_value(Prefab::create({.sceneId = prefabId, .name = "Enemy", .objects = std::move(a_objects)}));
        files.entries[asset.utf8()].text = editor_value(prefab.serialize());
    };
    publish({enemy, gun});
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    CUE_EDITOR_CHECK(app->place_prefab(files, asset).has_value());
    const std::string b(app->document().selected_object_id());
    CUE_EDITOR_CHECK(app->save_scene(files, second).has_value());
    const auto savedB = files.entries.at(second.utf8()).text;
    CUE_EDITOR_CHECK(app->new_scene("A").has_value() && app->place_prefab(files, asset).has_value());
    const std::string a(app->document().selected_object_id());
    CUE_EDITOR_CHECK(app->place_prefab(files, asset).has_value());
    const std::string custom(app->document().selected_object_id());
    auto values = *enemy.collider;
    values.halfExtents.x = 3;
    CUE_EDITOR_CHECK(app->set_component_values(custom, values).has_value());
    CUE_EDITOR_CHECK(app->remove_component(custom, EditorComponentKind::PointLight).has_value());
    const auto extra = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->reparent_object(extra, custom).has_value());
    CUE_EDITOR_CHECK(app->add_component(custom, EditorComponentKind::LineRenderer).has_value());
    math::floatTransform position;
    position.position.x = 18;
    CUE_EDITOR_CHECK(app->set_transform(custom, position).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, first).has_value());
    const auto savedA = files.entries.at(first.utf8()).text;
    CUE_EDITOR_CHECK(savedA.find("prefab.baseline=") != std::string::npos &&
                     savedA.find("prefab.baseline=") == savedA.rfind("prefab.baseline="));
    // v29 の対応表だけでは個別の変更を特定できない。誤って更新せず既存の値を維持する
    auto missing = savedA;
    const auto line = missing.find("prefab.baseline=");
    missing.erase(line, missing.find('\n', line) - line + 1);
    missing.replace(0, std::string_view("formatVersion=30").size(), "formatVersion=29");
    files.entries[first.utf8()].text = missing;
    CUE_EDITOR_CHECK(app->open_scene(files, first).has_value() && !app->update_prefab(files, asset, custom).has_value() &&
                     !app->document().is_dirty() && editor_object(*app, custom).collider->halfExtents.x == 3);
    files.entries[first.utf8()].text = savedA;
    CUE_EDITOR_CHECK(app->open_scene(files, first).has_value());
    auto scripts = editor_object(*app, custom).scripts;
    scripts[0].properties[0].number = 99;
    CUE_EDITOR_CHECK(app->set_scripts(custom, scripts).has_value() && app->document().is_dirty());
    const auto before = editor_value(app->document().scene().serialize());

    // 原本で別の値、同名の子、同型 Script を追加する。既存参照の付け替えは配置内で完結する
    enemy.collider->halfExtents.x = 2;
    enemy.collider->offset.y = 1;
    enemy.transform->position.x = 7;
    enemy.audioSource.emplace();
    enemy.scripts[0].properties[0].number = 4;
    enemy.scripts[0].properties[1].text = sight;
    aim.instanceId = "33800000-0000-4000-8000-000000000006";
    enemy.scripts.push_back(aim);
    gun.transform->position.z = 8;
    publish({scope, enemy, gun});
    const auto version = files.entries.at(asset.utf8()).text;
    CUE_EDITOR_CHECK(app->update_prefab(files, asset, scripts[0].properties[1].text).has_value());
    const auto after = editor_value(app->document().scene().serialize());
    CUE_EDITOR_CHECK(before != after && app->document().is_dirty() && files.entries.at(first.utf8()).text == savedA &&
                     files.entries.at(second.utf8()).text == savedB && files.entries.at(asset.utf8()).text == version);
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_value(app->document().scene().serialize()) == before);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_value(app->document().scene().serialize()) == after);
    const auto revision = app->document().revision();
    CUE_EDITOR_CHECK(app->update_prefab(files, asset, a).has_value() && app->document().revision() == revision);
    CUE_EDITOR_CHECK(app->save_scene(files, first).has_value() && app->open_scene(files, first).has_value());
    const auto &local = editor_object(*app, custom);
    CUE_EDITOR_CHECK(local.transform->position.x == 18 && local.collider->halfExtents.x == 3 &&
                     local.collider->offset.y == 1 && local.line && !local.pointLight &&
                     editor_object(*app, extra).parentObjectId == custom);
    CUE_EDITOR_CHECK(local.scripts.size() == 2 && local.scripts[0].properties[0].number == 99 &&
                     local.scripts[0].instanceId == scripts[0].instanceId);
    CUE_EDITOR_CHECK(editor_object(*app, a).collider->halfExtents.x == 2 &&
                     editor_object(*app, a).transform->position.x == 0 &&
                     editor_object(*app, a).scripts[0].properties[0].number == 4);
    for (const auto &id : {a, custom})
    {
        const auto &placed = editor_object(*app, id);
        CUE_EDITOR_CHECK(placed.audioSource && placed.scripts.size() == 2);
        const auto &added = editor_object(*app, placed.scripts[0].properties[1].text);
        const auto &old = editor_object(*app, placed.scripts[1].properties[1].text);
        CUE_EDITOR_CHECK(added.parentObjectId == id && added.prefabLink->sourceObjectId == sight &&
                         old.parentObjectId == id && old.prefabLink->sourceObjectId == barrel &&
                         old.transform->position.z == 8);
    }
    CUE_EDITOR_CHECK(app->open_scene(files, second).has_value() && !app->document().is_dirty() &&
                     editor_object(*app, b).collider->halfExtents.x == 0.5f);
    CUE_EDITOR_CHECK(app->update_prefab(files, asset, b).has_value() &&
                     editor_object(*app, b).collider->halfExtents.x == 2);
    CUE_EDITOR_CHECK(app->save_scene(files, second).has_value() && app->open_scene(files, second).has_value());
    CUE_EDITOR_CHECK(editor_value(app->document().scene().serialize()) == files.entries.at(second.utf8()).text);

    // 原本の削除と配置側の編集が衝突したときは、他の配置も含めて部分反映しない
    CUE_EDITOR_CHECK(app->open_scene(files, first).has_value());
    enemy.pointLight->range = 11;
    publish({enemy, gun, scope});
    const auto prior = editor_value(app->document().scene().serialize());
    const auto blocked = app->update_prefab(files, asset, a);
    CUE_EDITOR_CHECK(!blocked.has_value() && blocked.try_error()->operation.find("PointLight") != std::string::npos &&
                     editor_value(app->document().scene().serialize()) == prior && !app->document().is_dirty());
    enemy.pointLight->range = 4;
    const auto previousCollider = enemy.collider;
    enemy.collider.reset();
    publish({enemy, gun, scope});
    CUE_EDITOR_CHECK(!app->update_prefab(files, asset, custom).has_value() && editor_object(*app, a).collider &&
                     editor_object(*app, custom).collider->halfExtents.x == 3);
    enemy.collider = previousCollider;

    // Scene 固有の参照から削除予定の子を使っている場合、切れた参照を公開しない
    const auto removed = editor_object(*app, custom).scripts[0].properties[1].text;
    auto outside = aim;
    outside.properties[1].text = removed;
    CUE_EDITOR_CHECK(app->set_scripts(extra, {outside}).has_value());
    enemy.scripts.resize(1);
    enemy.scripts[0].properties[1].text = barrel;
    enemy.audioSource.reset();
    publish({enemy, gun});
    const auto broken = app->update_prefab(files, asset, a);
    CUE_EDITOR_CHECK(!broken.has_value() && broken.try_error()->operation.find("missing target") != std::string::npos &&
                     editor_object(*app, removed).parentObjectId == custom);
    CUE_EDITOR_CHECK(app->set_scripts(extra, {}).has_value() && app->update_prefab(files, asset, custom).has_value());
    CUE_EDITOR_CHECK(!editor_object(*app, custom).audioSource && editor_object(*app, custom).scripts.size() == 1 &&
                     editor_object(*app, custom).scripts[0].properties[0].number == 99);
    CUE_EDITOR_CHECK(std::ranges::none_of(
        app->document().scene().descriptor().objects, [](const auto &a_item)
        { return a_item.prefabLink && a_item.prefabLink->sourceObjectId == "33800000-0000-4000-8000-000000000003"; }));
    CUE_EDITOR_CHECK(app->undo().has_value() && editor_object(*app, removed).parentObjectId == custom &&
                     app->redo().has_value());

    // 配置側で消した子を無関係な更新で復活させない。削除と子の変更が衝突したら更新しない
    scope.name = "Aux";
    publish({enemy, gun, scope});
    CUE_EDITOR_CHECK(app->update_prefab(files, asset, custom).has_value());
    const auto &items = app->document().scene().descriptor().objects;
    const auto it = std::ranges::find_if(items, [&](const auto &a_item)
                                         { return a_item.parentObjectId == custom && a_item.name == "Aux"; });
    CUE_EDITOR_CHECK(it != items.end());
    const auto deleted = it->objectId;
    CUE_EDITOR_CHECK(app->delete_object(deleted).has_value());
    enemy.collider->offset.y = 2;
    publish({enemy, gun, scope});
    CUE_EDITOR_CHECK(app->update_prefab(files, asset, a).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, first).has_value() && app->open_scene(files, first).has_value());
    CUE_EDITOR_CHECK(
        std::ranges::count(app->document().scene().descriptor().objects, "Aux", &SceneObjectDescriptor::name) == 1);
    scope.name = "Updated";
    publish({enemy, gun, scope});
    CUE_EDITOR_CHECK(!app->update_prefab(files, asset, custom).has_value() && !app->document().is_dirty());
    files.entries.erase(asset.utf8());
    CUE_EDITOR_CHECK(!app->update_prefab(files, asset, a).has_value() && !app->document().is_dirty());
    return 0;
}

/// @brief 項目と配置全体の操作を、同じ原本の別配置・ファイル・履歴の三者で検証する
static int test_prefab_overrides()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto prefabId = "33900000-0000-4000-8000-000000000001";
    constexpr auto rootId = "33900000-0000-4000-8000-000000000002";
    constexpr auto gunId = "33900000-0000-4000-8000-000000000003";
    ScriptDescriptor aim{.instanceId = "33900000-0000-4000-8000-000000000004", .typeId = "game.Aim"};
    aim.properties = {{"speed", ScriptPropertyKind::Number, 1},
                      {.propertyId = "target", .kind = ScriptPropertyKind::Object, .text = gunId}};
    SceneObjectDescriptor root{.objectId = rootId, .name = "Enemy", .scripts = {aim}};
    root.collider.emplace();
    SceneObjectDescriptor gun{.objectId = gunId, .name = "Gun", .parentObjectId = rootId};
    const auto asset = editor_value(Path::create("/Content/Enemy.cueprefab"));
    const auto scene = editor_value(Path::create("/Content/Scenes/Stage.cuescene"));
    EditorMemoryFiles files;
    files.entries[asset.utf8()].text = editor_value(
        editor_value(Prefab::create({.sceneId = prefabId, .name = "Enemy", .objects = {root, gun}})).serialize());
    const auto file = [&] { return files.entries.at(asset.utf8()).text; };
    const auto initial = file();
    unsigned ids = 0;
    bool failWorld = false;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids, &failWorld)));
    CUE_EDITOR_CHECK(app->place_prefab(files, asset).has_value());
    const std::string a(app->document().selected_object_id());
    CUE_EDITOR_CHECK(app->place_prefab(files, asset).has_value());
    const std::string b(app->document().selected_object_id());
    const auto weapon = [&](const std::string &a_id)
    { return editor_object(*app, a_id).scripts[0].properties[1].text; };
    const auto firstGun = weapon(a);
    const auto otherGun = weapon(b);
    const auto inspect = [&] { return editor_value(inspect_prefab_overrides(app->document(), firstGun)); };
    const auto contents = [&] { return editor_value(app->document().scene().serialize()); };
    const auto current = [&](const std::string &a_id, PrefabOperation a_op, std::optional<std::size_t> a_item = {})
    { return PrefabEdit{a_op, editor_object(*app, a_id).prefabLink->placementId, app->document().revision(), a_item}; };
    const auto edit = [&](const std::string &a_id, PrefabOperation a_op, std::optional<std::size_t> a_item = {})
    { return app->edit_prefab(files, asset, a_id, current(a_id, a_op, a_item)); };
    using op = PrefabOperation;
    CUE_EDITOR_CHECK(firstGun != otherGun && inspect().items.empty());
    auto pose = *root.transform;
    pose.position.x = 17;
    pose.scale.z = 3;
    CUE_EDITOR_CHECK(app->set_transform(a, pose).has_value());
    auto values = *root.collider;
    values.halfExtents.x = 4;
    CUE_EDITOR_CHECK(app->set_component_values(a, values).has_value());
    auto scripts = editor_object(*app, a).scripts;
    scripts[0].properties[0].number = 7;
    CUE_EDITOR_CHECK(app->set_scripts(a, scripts).has_value());
    const auto differences = inspect();
    CUE_EDITOR_CHECK(differences.items.size() == 4 && differences.linkedPlacements == 2 &&
                     differences.linkedObjects == 2);
    const auto index = [&](std::string_view a_field)
    {
        return static_cast<std::size_t>(std::ranges::find(differences.items, a_field, &PrefabDifference::field) -
                                        differences.items.begin());
    };
    const auto extent = index("Collider.halfExtents");
    CUE_EDITOR_CHECK(extent < differences.items.size() &&
                     differences.items[extent].original != differences.items[extent].current);
    CUE_EDITOR_CHECK(!edit(a, op::Apply, index("Transform.position")).has_value());
    CUE_EDITOR_CHECK(!edit(a, op::Apply, 99).has_value());

    // 原本更新前に Preview が失敗した場合と、実際のファイル置換に失敗した場合の両方を検査する
    const auto before = contents();
    const auto action = current(a, op::Apply, extent);
    failWorld = true;
    CUE_EDITOR_CHECK(!edit(a, op::Apply, extent).has_value() && file() == initial && contents() == before);
    failWorld = false;
    files.failSave = true;
    CUE_EDITOR_CHECK(!edit(a, op::Apply, extent).has_value() && file() == initial && contents() == before);
    files.failSave = false;
    CUE_EDITOR_CHECK(app->edit_prefab(files, asset, firstGun, action).has_value());
    const auto applied = file();
    const auto after = contents();
    CUE_EDITOR_CHECK(applied != initial && inspect().items.size() == 3);
    CUE_EDITOR_CHECK(editor_object(*app, b).collider == values &&
                     editor_object(*app, b).scripts[0].properties[0].number == 1);
    CUE_EDITOR_CHECK(!app->edit_prefab(files, asset, a, action).has_value());
    CUE_EDITOR_CHECK(!app->undo().has_value() && contents() == after && file() == applied);
    files.entries[asset.utf8()].text += "\n";
    CUE_EDITOR_CHECK(!app->undo(&files).has_value() && contents() == after && file() == applied + "\n");
    files.entries[asset.utf8()].text = applied;
    files.failSave = true;
    CUE_EDITOR_CHECK(!app->save_scene(files, scene).has_value() && app->document().is_dirty() &&
                     contents() == after && file() == applied);
    CUE_EDITOR_CHECK(!app->undo(&files).has_value() && contents() == after && file() == applied);
    files.failSave = false;
    CUE_EDITOR_CHECK(app->undo(&files).has_value() && contents() == before && file() == initial);
    files.failSave = true;
    CUE_EDITOR_CHECK(!app->redo(&files).has_value() && contents() == before && file() == initial);
    files.failSave = false;
    CUE_EDITOR_CHECK(app->redo(&files).has_value() && contents() == after && file() == applied);

    // 原本の古い版を使った反映を防ぎ、Revert では他の配置にも原本にも書き込まない
    files.entries[asset.utf8()].text = initial;
    CUE_EDITOR_CHECK(!edit(a, op::Apply).has_value() && contents() == after && file() == initial);
    CUE_EDITOR_CHECK(!edit(a, op::Revert).has_value() && contents() == after);
    files.entries[asset.utf8()].text = applied;
    CUE_EDITOR_CHECK(edit(a, op::Revert, index("Transform.position")).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, a).transform->position.x == 0 &&
                     editor_object(*app, a).transform->scale.z == 3);
    CUE_EDITOR_CHECK(app->undo().has_value() && contents() == after);
    CUE_EDITOR_CHECK(edit(firstGun, op::Revert).has_value() && inspect().items.size() == 2 && file() == applied);
    CUE_EDITOR_CHECK(editor_object(*app, a).scripts[0].properties[0].number == 1 &&
                     editor_object(*app, a).transform->position.x == 17);
    CUE_EDITOR_CHECK(app->undo().has_value() && contents() == after);
    CUE_EDITOR_CHECK(app->rename_object(firstGun, "Cannon").has_value());
    CUE_EDITOR_CHECK(edit(firstGun, op::Apply).has_value());
    const auto updated = editor_value(Prefab::parse(file()));
    const auto &source = updated.objects().descriptor().objects.front();
    CUE_EDITOR_CHECK(source.transform->position.x == 0 && source.transform->scale.z == 1 &&
                     source.scripts.front().properties[1].text == gunId &&
                     source.scripts[0].instanceId == aim.instanceId);
    CUE_EDITOR_CHECK(editor_object(*app, b).scripts[0].properties[0].number == 7 &&
                     editor_object(*app, b).transform->position.x == 0);
    CUE_EDITOR_CHECK(weapon(b) == otherGun && editor_object(*app, otherGun).name == "Cannon");
    CUE_EDITOR_CHECK(inspect().items.size() == 2 && !edit(a, op::Apply).has_value());

    // 3 本のうち中央だけを復元しても末尾へ移動せず、実行順・設定・配置 ID が一致する
    auto three = editor_object(*app, a).scripts;
    three.push_back({.instanceId = "33900000-0000-4000-8000-000000000010", .typeId = "game.Check"});
    three.push_back({.instanceId = "33900000-0000-4000-8000-000000000011", .typeId = "game.Fire"});
    CUE_EDITOR_CHECK(app->set_scripts(a, three).has_value() && edit(a, op::Apply).has_value());
    auto two = three;
    two.erase(two.begin() + 1);
    CUE_EDITOR_CHECK(app->set_scripts(a, two).has_value());
    const auto field = [&](const std::string &a_name)
    {
        const auto rows = inspect();
        return static_cast<std::size_t>(std::ranges::find(rows.items, a_name, &PrefabDifference::field) -
                                        rows.items.begin());
    };
    CUE_EDITOR_CHECK(edit(a, op::Revert, field("Script." + three[1].instanceId)).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, a).scripts == three && inspect().items.size() == 2);

    // 配置外の参照を原本に混ぜない。関連付けのない子を追加・削除したときの復元も確認する
    auto external = three;
    external[0].properties[1].text = otherGun;
    const auto oldSource = file();
    CUE_EDITOR_CHECK(app->set_scripts(a, external).has_value() && !edit(a, op::Apply).has_value());
    CUE_EDITOR_CHECK(file() == oldSource && weapon(a) == otherGun && edit(a, op::Revert).has_value());
    const auto initialCount = app->document().scene().descriptor().objects.size();
    const auto cube = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->reparent_object(cube, a).has_value());
    const auto extra = contents();
    CUE_EDITOR_CHECK(edit(a, op::Revert).has_value() && contents().find(cube) == std::string::npos);
    CUE_EDITOR_CHECK(app->undo().has_value() && contents() == extra);
    // ID の生成側が既存の Object ID を返しても、配置の対応を誤って上書きしない
    const auto savedIds = ids;
    --ids;
    CUE_EDITOR_CHECK(!edit(a, op::Apply).has_value() && contents() == extra && file() == oldSource);
    ids = savedIds;
    CUE_EDITOR_CHECK(edit(a, op::Apply).has_value() && editor_object(*app, cube).prefabLink);
    const auto cubeSource = editor_object(*app, cube).prefabLink->sourceObjectId;
    CUE_EDITOR_CHECK(cubeSource != cube && app->document().scene().descriptor().objects.size() == initialCount + 2);
    CUE_EDITOR_CHECK(app->delete_object(cube).has_value() && edit(a, op::Revert).has_value());
    const auto &objects = app->document().scene().descriptor().objects;
    CUE_EDITOR_CHECK(objects.size() == initialCount + 2 &&
                     std::ranges::count_if(objects,
                                           [&](const auto &a_item)
                                           {
                                               return a_item.prefabLink &&
                                                      a_item.prefabLink->sourceObjectId == cubeSource &&
                                                      a_item.parentObjectId == a && a_item.objectId != cube &&
                                                      a_item.mesh.has_value();
                                           }) == 1);
    CUE_EDITOR_CHECK(app->undo().has_value() && edit(a, op::Apply).has_value());
    CUE_EDITOR_CHECK(app->document().scene().descriptor().objects.size() == initialCount);

    // 場所の異なる配置を解除しても Script の参照、親子と姿勢は残り、次回の反映は届かない
    const auto linked = contents();
    const auto saved = file();
    CUE_EDITOR_CHECK(app->edit_prefab(files, {}, firstGun, current(firstGun, op::Unpack)).has_value());
    const auto unlinked = contents();
    CUE_EDITOR_CHECK(linked != unlinked && file() == saved && !editor_object(*app, a).prefabSourceId &&
                     !editor_object(*app, a).prefabLink && !editor_object(*app, firstGun).prefabLink);
    CUE_EDITOR_CHECK(app->undo().has_value() && contents() == linked && app->redo().has_value() &&
                     contents() == unlinked);
    CUE_EDITOR_CHECK(app->save_scene(files, scene).has_value() && app->open_scene(files, scene).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, firstGun).parentObjectId == a && weapon(a) == firstGun &&
                     editor_object(*app, a).transform->position.x == 17 &&
                     editor_object(*app, a).transform->scale.z == 3);
    CUE_EDITOR_CHECK(app->rename_object(otherGun, "Laser").has_value() && edit(b, op::Apply).has_value());
    CUE_EDITOR_CHECK(editor_object(*app, firstGun).name == "Cannon" && editor_object(*app, otherGun).name == "Laser");
    return 0;
}

/// @brief 武器・砲台・敵・編隊の直接の反映先と、解決失敗からの復旧を確認する
static int test_nested_prefab()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto weaponId = "34000000-0000-4000-8000-000000000001";
    constexpr auto gunId = "34000000-0000-4000-8000-000000000002";
    constexpr auto muzzleId = "34000000-0000-4000-8000-000000000003";
    constexpr auto enemyId = "34000000-0000-4000-8000-000000000004";
    constexpr auto rootId = "34000000-0000-4000-8000-000000000005";
    const auto weapon = editor_value(Path::create("/Content/Weapon.cueprefab"));
    const auto enemy = editor_value(Path::create("/Content/Scenes/Enemy.cueprefab"));
    const auto group = editor_value(Path::create("/Content/Formation.cueprefab"));
    const auto scene = editor_value(Path::create("/Content/Scenes/Stage.cuescene"));
    EditorMemoryFiles files;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    ScriptDescriptor fire{.instanceId = "34000000-0000-4000-8000-000000000006", .typeId = "game.Fire"};
    fire.properties = {{"power", ScriptPropertyKind::Number, 3},
                       {.propertyId = "muzzle", .kind = ScriptPropertyKind::Object, .text = muzzleId}};
    SceneObjectDescriptor gun{.objectId = gunId, .name = "Weapon", .scripts = {fire}};
    gun.collider.emplace();
    SceneObjectDescriptor muzzle{.objectId = muzzleId, .name = "Muzzle", .parentObjectId = gunId};
    const auto write = [&](const Path &a_file, const SceneDescriptor &a_source)
    { files.entries[a_file.utf8()].text = editor_value(editor_value(Prefab::compose(a_source)).serialize()); };
    write(weapon, {.sceneId = weaponId, .name = "Weapon", .objects = {gun, muzzle}});
    SceneObjectDescriptor body{.objectId = rootId, .name = "Enemy"};
    write(enemy, {.sceneId = enemyId, .name = "Enemy", .objects = {body}});
    CUE_EDITOR_CHECK(app->open_scene(files, enemy).has_value());
    const auto self = app->place_prefab(files, enemy);
    CUE_EDITOR_CHECK(!self.has_value() && self.try_error()->operation.starts_with("Prefab.nested.cycle") &&
                     !app->document().is_dirty());
    CUE_EDITOR_CHECK(app->place_prefab(files, weapon).has_value());
    const std::string mount(app->document().selected_object_id());
    CUE_EDITOR_CHECK(app->reparent_object(mount, rootId).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, enemy).has_value());
    const auto enemyText = files.entries.at(enemy.utf8()).text;
    CUE_EDITOR_CHECK(enemyText.starts_with("prefabVersion=21") && !Prefab::parse_snapshot(enemyText).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, enemy).has_value() && !app->document().is_dirty());
    CUE_EDITOR_CHECK(editor_object(*app, mount).prefabLink->prefabId == weaponId);
    const auto apply = [&](const std::string &a_id, const Path &a_path)
    {
        const auto link = editor_object(*app, a_id).prefabLink;
        return app->edit_prefab(files, a_path, a_id,
                                {PrefabOperation::Apply, link->placementId, app->document().revision()});
    };
    auto collider = *gun.collider;
    collider.halfExtents.y = 2;
    CUE_EDITOR_CHECK(app->set_component_values(mount, collider).has_value() && apply(mount, weapon).has_value());
    CUE_EDITOR_CHECK(editor_value(Prefab::load(files, weapon)).objects().descriptor().objects.front().collider ==
                         collider &&
                     files.entries.at(enemy.utf8()).text == enemyText);
    CUE_EDITOR_CHECK(app->save_scene(files, enemy).has_value());

    // 編隊を通常の Scene で組み、2 体のうち一方だけ発射設定を変更する
    CUE_EDITOR_CHECK(app->new_scene("Setup").has_value());
    const auto leader = editor_value(app->add_cube());
    CUE_EDITOR_CHECK(app->place_prefab(files, enemy).has_value());
    const std::string left(app->document().selected_object_id());
    CUE_EDITOR_CHECK(app->reparent_object(left, leader).has_value());
    CUE_EDITOR_CHECK(app->place_prefab(files, enemy).has_value());
    const std::string right(app->document().selected_object_id());
    CUE_EDITOR_CHECK(app->reparent_object(right, leader).has_value());
    auto pose = *body.transform;
    pose.position.x = 8;
    CUE_EDITOR_CHECK(app->set_transform(right, pose).has_value());
    const auto child = [&](const std::string &a_parent)
    {
        for (const auto &item : app->document().scene().descriptor().objects)
        {
            if (item.parentObjectId == a_parent && !item.scripts.empty())
            {
                return item.objectId;
            }
        }
        return std::string{};
    };
    const auto firstGun = child(left);
    const auto secondGun = child(right);
    CUE_EDITOR_CHECK(!firstGun.empty() && !secondGun.empty() && firstGun != secondGun);
    const auto firstLink = editor_object(*app, firstGun).prefabLink;
    const auto secondLink = editor_object(*app, secondGun).prefabLink;
    CUE_EDITOR_CHECK(firstLink->prefabId == enemyId && firstLink->placementId != secondLink->placementId);
    auto scripts = editor_object(*app, firstGun).scripts;
    scripts[0].properties[0].number = 9;
    CUE_EDITOR_CHECK(app->set_scripts(firstGun, scripts).has_value() &&
                     app->create_prefab(files, group, leader).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, group).has_value());
    const auto groupId = app->document().scene().descriptor().sceneId;
    CUE_EDITOR_CHECK(editor_object(*app, firstGun).prefabLink == firstLink);
    CUE_EDITOR_CHECK(app->new_scene("Stage").has_value() && app->place_prefab(files, group).has_value());
    const std::string sceneGroup(app->document().selected_object_id());
    const auto previous = files.entries.at(group.utf8()).text;
    const auto originalEnemy = files.entries.at(enemy.utf8()).text;
    CUE_EDITOR_CHECK(app->save_scene(files, scene).has_value());
    CUE_EDITOR_CHECK(app->place_prefab(files, enemy).has_value());
    const auto extra = std::string(app->document().selected_object_id());
    const auto extraSource = editor_object(*app, extra).prefabLink->prefabId;
    CUE_EDITOR_CHECK(extraSource == enemyId);
    // 末端だけを変更する。新規の子の配置 ID は再解決のたびに変わらない
    gun.collider = collider;
    gun.collider->isTrigger = true;
    gun.scripts[0].properties[0].number = 5;
    // 異なる Object で同じ Script ID が使われても、追加された配置先の ID は衝突させない
    gun.scripts.push_back({.instanceId = "34000000-0000-4000-8000-000000000008", .typeId = "game.Extra"});
    muzzle.scripts.push_back(gun.scripts.back());
    SceneObjectDescriptor sight{
        .objectId = "34000000-0000-4000-8000-000000000007", .name = "Sight", .parentObjectId = gunId};
    write(weapon, {.sceneId = weaponId, .name = "Weapon", .objects = {gun, muzzle, sight}});
    const auto changedWeapon = files.entries.at(weapon.utf8()).text;

    // 同じ Scene で複数の原本を更新する。途中に欠落があれば全配置・履歴とも変更しない
    const auto checkpoint = editor_value(app->document().scene().serialize());
    const auto sequence = app->document().revision();
    files.entries.erase(group.utf8());
    const auto interrupted = app->update_all_prefabs(files);
    CUE_EDITOR_CHECK(
        !interrupted.has_value() && interrupted.try_error()->operation.starts_with("Prefab.nested.missing") &&
        app->document().revision() == sequence && editor_value(app->document().scene().serialize()) == checkpoint);
    files.entries[group.utf8()].text = previous;
    CUE_EDITOR_CHECK(app->update_all_prefabs(files).has_value() && app->document().selected_object_id() == extra);
    CUE_EDITOR_CHECK(
        std::ranges::count(app->document().scene().descriptor().objects, "Sight", &SceneObjectDescriptor::name) == 3);
    const auto synchronized = editor_value(app->document().scene().serialize());
    CUE_EDITOR_CHECK(synchronized != checkpoint && app->undo().has_value() &&
                     editor_value(app->document().scene().serialize()) == checkpoint && app->redo().has_value() &&
                     editor_value(app->document().scene().serialize()) == synchronized);
    CUE_EDITOR_CHECK(app->undo().has_value() && app->undo().has_value() &&
                     app->document().selected_object_id() == sceneGroup);
    CUE_EDITOR_CHECK(app->update_prefab(files, group, sceneGroup).has_value());
    const auto revision = app->document().revision();
    CUE_EDITOR_CHECK(app->update_prefab(files, group, sceneGroup).has_value() &&
                     app->document().revision() == revision);
    CUE_EDITOR_CHECK(files.entries.at(enemy.utf8()).text == originalEnemy &&
                     files.entries.at(group.utf8()).text == previous);
    unsigned weapons = 0;
    unsigned sights = 0;
    std::string placedGun;
    for (const auto &item : app->document().scene().descriptor().objects)
    {
        if (item.name == "Sight")
        {
            ++sights;
        }
        if (!item.scripts.empty() && item.scripts.front().typeId == "game.Fire")
        {
            const auto &parent = editor_object(*app, *item.parentObjectId);
            const auto &script = item.scripts.front();
            CUE_EDITOR_CHECK(item.prefabLink->prefabId == groupId && item.collider->isTrigger &&
                             editor_object(*app, script.properties[1].text).parentObjectId == item.objectId);
            CUE_EDITOR_CHECK(script.properties[0].number == (parent.transform->position.x == 8 ? 5 : 9));
            const auto &socket = editor_object(*app, script.properties[1].text);
            CUE_EDITOR_CHECK(item.scripts.size() == 2 && socket.scripts.size() == 1 &&
                             item.scripts.back().instanceId != socket.scripts.front().instanceId);
            ++weapons;
            placedGun = item.objectId;
        }
    }
    CUE_EDITOR_CHECK(weapons == 2 && sights == 2);
    CUE_EDITOR_CHECK(app->rename_object(placedGun, "Custom").has_value() && apply(placedGun, group).has_value());
    CUE_EDITOR_CHECK(editor_value(Prefab::load(files, group)).has_nested() &&
                     files.entries.at(enemy.utf8()).text == originalEnemy &&
                     files.entries.at(weapon.utf8()).text == changedWeapon);
    CUE_EDITOR_CHECK(app->undo(&files).has_value() && files.entries.at(group.utf8()).text == previous);
    CUE_EDITOR_CHECK(app->redo(&files).has_value() && app->save_scene(files, scene).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, scene).has_value() && editor_object(*app, placedGun).name == "Custom");

    // 参照先の欠落と外部で作られた循環は親の保存・配置を拒否し、ファイルを直すだけで再試行できる
    CUE_EDITOR_CHECK(app->open_scene(files, enemy).has_value() && app->document().is_dirty());
    files.entries.erase(weapon.utf8());
    const auto missing = app->save_scene(files, enemy);
    CUE_EDITOR_CHECK(!missing.has_value() && missing.try_error()->operation.find(weaponId) != std::string::npos &&
                     files.entries.at(enemy.utf8()).text == originalEnemy);
    files.entries[weapon.utf8()].text = changedWeapon;
    files.entries["/Content/Duplicate.cueprefab"].text = changedWeapon;
    const auto duplicate = app->save_scene(files, enemy);
    CUE_EDITOR_CHECK(!duplicate.has_value() &&
                     duplicate.try_error()->operation.starts_with("Prefab.nested.duplicate") &&
                     files.entries.at(enemy.utf8()).text == originalEnemy);
    files.entries.erase("/Content/Duplicate.cueprefab");
    CUE_EDITOR_CHECK(app->save_scene(files, enemy).has_value() && !app->document().is_dirty());
    const auto cycle = app->place_prefab(files, group);
    CUE_EDITOR_CHECK(!cycle.has_value() && cycle.try_error()->operation.starts_with("Prefab.nested.cycle"));
    const auto safe = files.entries.at(enemy.utf8()).text;
    auto recursive = editor_value(Prefab::load(files, group)).objects().descriptor();
    recursive.sceneId = weaponId;
    write(weapon, recursive);
    const auto blocked = app->save_scene(files, enemy);
    CUE_EDITOR_CHECK(!blocked.has_value() && blocked.try_error()->operation.starts_with("Prefab.nested.cycle") &&
                     files.entries.at(enemy.utf8()).text == safe);
    files.entries[weapon.utf8()].text = changedWeapon;
    CUE_EDITOR_CHECK(app->save_scene(files, enemy).has_value() && app->open_scene(files, group).has_value());
    return 0;
}

/// @brief 基底、派生型、個別配置の差分を武器付きの敵で検査する。継承を外さず直近の値へ戻せる
static int test_prefab_variant()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto enemyId = "34100000-0000-4000-8000-000000000001";
    constexpr auto bodyId = "34100000-0000-4000-8000-000000000002";
    constexpr auto weaponId = "34100000-0000-4000-8000-000000000003";
    constexpr auto heavyId = "34100000-0000-4000-8000-000000000004";
    constexpr auto steel = "34100000-0000-4000-8000-000000000005";
    constexpr auto gold = "34100000-0000-4000-8000-000000000006";
    const auto weapon = editor_value(Path::create("/Content/Weapon.cueprefab"));
    const auto enemy = editor_value(Path::create("/Content/Enemy.cueprefab"));
    const auto elite = editor_value(Path::create("/Content/Scenes/Elite.cueprefab"));
    const auto boss = editor_value(Path::create("/Content/Boss.cueprefab"));
    const auto stage = editor_value(Path::create("/Content/Scenes/Stage.cuescene"));
    EditorMemoryFiles files;
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    ScriptDescriptor stats{.instanceId = "34100000-0000-4000-8000-000000000007", .typeId = "game.Stats"};
    stats.properties = {{"hp", ScriptPropertyKind::Number, 100},
                        {.propertyId = "weapon", .kind = ScriptPropertyKind::Prefab, .text = weaponId}};
    SceneObjectDescriptor body{.objectId = bodyId, .name = "Enemy", .scripts = {stats}};
    body.mesh.emplace();
    body.material = SceneMaterialDescriptor{steel};
    body.collider.emplace();
    SceneObjectDescriptor gun{.objectId = "34100000-0000-4000-8000-000000000008", .name = "Gun"};
    const auto write = [&](const Path &a_path, SceneDescriptor a_value)
    {
        files.entries[a_path.utf8()].text = editor_value(editor_value(Prefab::compose(std::move(a_value))).serialize());
    };
    write(weapon, {.sceneId = weaponId, .name = "Weapon", .objects = {gun}});
    write(editor_value(Path::create("/Content/Heavy.cueprefab")),
          {.sceneId = heavyId, .name = "Heavy", .objects = {gun}});
    write(enemy, {.sceneId = enemyId, .name = "Enemy", .objects = {body}});
    CUE_EDITOR_CHECK(app->open_scene(files, enemy).has_value() && app->place_prefab(files, weapon).has_value());
    const std::string mounted(app->document().selected_object_id());
    CUE_EDITOR_CHECK(app->reparent_object(mounted, bodyId).has_value());
    CUE_EDITOR_CHECK(!app->create_prefab_variant(files, enemy, elite).has_value() &&
                     !files.entries.contains(elite.utf8()));
    CUE_EDITOR_CHECK(app->save_scene(files, enemy).has_value());
    const auto before = files.entries.at(enemy.utf8()).text;
    CUE_EDITOR_CHECK(app->create_prefab_variant(files, enemy, elite).has_value() && !app->document().is_dirty() &&
                     app->document().selected_object_id() == mounted);
    const auto initial = files.entries.at(elite.utf8()).text;
    CUE_EDITOR_CHECK(initial.starts_with("prefabVersion=22") && !Prefab::parse_snapshot(initial).has_value());
    CUE_EDITOR_CHECK(!app->create_prefab_variant(files, enemy, elite).has_value() &&
                     files.entries.at(elite.utf8()).text == initial && files.entries.at(enemy.utf8()).text == before);

    const auto descriptor = [&]() -> const SceneDescriptor & { return app->document().scene().descriptor(); };
    const auto root = [&] { return descriptor().objects.front().objectId; };
    const auto object = [&](const std::string &a_id) -> const SceneObjectDescriptor &
    { return editor_object(*app, a_id); };
    const auto setHp = [&](const std::string &a_id, double a_hp)
    {
        auto scripts = object(a_id).scripts;
        scripts[0].properties[0].number = a_hp;
        return app->set_scripts(a_id, scripts);
    };
    const auto hp = [&](const std::string &a_id) { return object(a_id).scripts[0].properties[0].number; };
    using op = PrefabOperation;
    const auto edit =
        [&](const Path &a_source, const std::string &a_id, op a_op, std::optional<std::size_t> a_item = {})
    {
        return app->edit_prefab(files, a_source, a_id,
                                {a_op, object(a_id).prefabLink->placementId, app->document().revision(), a_item});
    };
    CUE_EDITOR_CHECK(app->open_scene(files, elite).has_value() && !app->document().is_dirty());
    const auto eliteRoot = root();
    const auto eliteId = descriptor().sceneId;
    const auto basePlacement = descriptor().prefabBasePlacementId;
    CUE_EDITOR_CHECK(eliteId != enemyId && eliteRoot != bodyId && !basePlacement.empty() &&
                     object(eliteRoot).prefabLink->placementId == basePlacement &&
                     object(eliteRoot).prefabLink->prefabId == enemyId);
    // 継承の目印が欠けた定義や不明な配置を通常の Prefab として読み流さない
    const std::string marker = "prefab.base=" + basePlacement + "\n";
    const auto offset = initial.find(marker);
    CUE_EDITOR_CHECK(offset != std::string::npos);
    CUE_EDITOR_CHECK(!Prefab::parse(std::string(initial).erase(offset, marker.size())).has_value());
    CUE_EDITOR_CHECK(!Prefab::parse(std::string(initial).insert(offset, marker)).has_value());
    CUE_EDITOR_CHECK(
        !Prefab::parse(std::string(initial).replace(offset, marker.size(), "prefab.base=" + eliteId + "\n"))
             .has_value());
    CUE_EDITOR_CHECK(!app->delete_object(eliteRoot).has_value() && !app->document().is_dirty() &&
                     descriptor().prefabBasePlacementId == basePlacement);
    auto scripts = object(eliteRoot).scripts;
    scripts[0].properties[0].number = 200;
    scripts[0].properties[1].text = heavyId;
    CUE_EDITOR_CHECK(app->set_scripts(eliteRoot, scripts).has_value() &&
                     app->set_material(eliteRoot, gold).has_value());
    auto pose = *body.transform;
    pose.scale.x = 2;
    CUE_EDITOR_CHECK(app->set_transform(eliteRoot, pose).has_value());
    const auto differences = editor_value(inspect_prefab_overrides(app->document(), eliteRoot));
    CUE_EDITOR_CHECK(differences.items.size() == 4 &&
                     std::ranges::none_of(differences.items, &PrefabDifference::isPlacementTransform));
    CUE_EDITOR_CHECK(!edit(enemy, eliteRoot, op::Apply).has_value() && !edit(enemy, eliteRoot, op::Unpack).has_value());
    CUE_EDITOR_CHECK(files.entries.at(enemy.utf8()).text == before && app->save_scene(files, elite).has_value());

    // 共通値と末端の武器を変更する。派生型の保存済みの上書きは個別の項目だけに効く
    auto base = editor_value(Prefab::parse(before)).objects().descriptor();
    base.objects.front().collider->halfExtents.x = 4;
    base.objects.front().transform->position.y = 3;
    base.objects.front().scripts[0].properties[0].number = 120;
    write(enemy, base);
    gun.name = "Turret";
    write(weapon, {.sceneId = weaponId, .name = "Weapon", .objects = {gun}});
    CUE_EDITOR_CHECK(app->open_scene(files, elite).has_value() && app->document().is_dirty());
    CUE_EDITOR_CHECK(root() == eliteRoot && hp(eliteRoot) == 200 && object(eliteRoot).material->assetId == gold &&
                     object(eliteRoot).scripts[0].properties[1].text == heavyId &&
                     object(eliteRoot).collider->halfExtents.x == 4 && object(eliteRoot).transform->position.y == 3 &&
                     object(eliteRoot).transform->scale.x == 2 && descriptor().objects.back().name == "Turret" &&
                     descriptor().objects.back().parentObjectId == eliteRoot);
    CUE_EDITOR_CHECK(app->save_scene(files, elite).has_value());
    CUE_EDITOR_CHECK(edit(enemy, eliteRoot, op::Revert).has_value() && hp(eliteRoot) == 120 &&
                     object(eliteRoot).material->assetId == steel && object(eliteRoot).transform->scale.x == 1 &&
                     object(eliteRoot).scripts[0].properties[1].text == weaponId);
    CUE_EDITOR_CHECK(app->undo().has_value() && hp(eliteRoot) == 200 && !app->document().is_dirty());

    // さらに派生した Boss は、通常敵まで飛ばさず直近の Elite から値を引き継ぐ
    CUE_EDITOR_CHECK(app->create_prefab_variant(files, elite, boss).has_value() &&
                     app->open_scene(files, boss).has_value());
    const auto bossRoot = root();
    CUE_EDITOR_CHECK(setHp(bossRoot, 400).has_value() && edit(elite, bossRoot, op::Revert, 0).has_value() &&
                     hp(bossRoot) == 200);
    CUE_EDITOR_CHECK(app->new_scene("Stage").has_value() && app->place_prefab(files, elite).has_value());
    const std::string placed(app->document().selected_object_id());
    pose.position.x = 10;
    CUE_EDITOR_CHECK(app->set_transform(placed, pose).has_value() && setHp(placed, 300).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, stage).has_value() && app->open_scene(files, stage).has_value());
    CUE_EDITOR_CHECK(hp(placed) == 300 && edit(elite, placed, op::Revert).has_value() && hp(placed) == 200 &&
                     object(placed).transform->position.x == 10);
    const auto common = files.entries.at(enemy.utf8()).text;
    CUE_EDITOR_CHECK(setHp(placed, 250).has_value() && edit(elite, placed, op::Apply).has_value() &&
                     files.entries.at(enemy.utf8()).text == common);
    CUE_EDITOR_CHECK(app->open_scene(files, elite).has_value() && descriptor().prefabBasePlacementId == basePlacement &&
                     hp(eliteRoot) == 250 && object(eliteRoot).transform->position.x == 0);
    const auto saved = files.entries.at(elite.utf8()).text;
    CUE_EDITOR_CHECK(setHp(eliteRoot, 275).has_value());
    files.entries.erase(enemy.utf8());
    const auto missing = app->save_scene(files, elite);
    CUE_EDITOR_CHECK(!missing.has_value() && missing.try_error()->operation.starts_with("Prefab.nested.missing") &&
                     files.entries.at(elite.utf8()).text == saved && hp(eliteRoot) == 275 &&
                     app->document().is_dirty());
    // 外部で壊れた継承も保存前に拒否する。修復後に編集中の値をそのまま保存できる
    auto cycle = editor_value(Prefab::load(files, boss)).objects().descriptor();
    cycle.sceneId = enemyId;
    write(enemy, cycle);
    auto blocked = app->save_scene(files, elite);
    CUE_EDITOR_CHECK(!blocked.has_value() && blocked.try_error()->operation.starts_with("Prefab.nested.cycle") &&
                     files.entries.at(elite.utf8()).text == saved && !app->open_scene(files, boss).has_value() &&
                     hp(eliteRoot) == 275);
    files.entries[enemy.utf8()].text = common;
    CUE_EDITOR_CHECK(app->save_scene(files, elite).has_value() && app->open_scene(files, boss).has_value() &&
                     hp(bossRoot) == 275);
    return 0;
}

/// @brief 同一 Model の差し替えを個別に編集し、Prefab と Scene への保存後も保持する
static int test_material_slots()
{
    using namespace cue;
    using namespace cue::tests;
    constexpr auto modelId = "f462132f-62a8-41bf-bcf8-ad334d932ead";
    constexpr auto slotId = "76b9622a-7c52-4dc4-a13c-57ec70b50ed4";
    constexpr auto materialId = "4d5bfee4-b866-4123-89ac-12f17afd164b";
    unsigned ids = 0;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids)));
    EditorMemoryFiles files;
    const auto scenePath = editor_value(Path::create("/Content/Scenes/Slot.cuescene"));
    const auto prefabPath = editor_value(Path::create("/Content/Slot.cueprefab"));
    const auto first = editor_value(app->add_mesh_object("Default", modelId));
    const auto second = editor_value(app->add_mesh_object("Override", modelId));
    const auto matchesSlot = [&](const SceneObjectDescriptor &a_object)
    {
        const auto &slots = a_object.materialSlotOverrides;
        return slots.size() == 1 && slots.front().slotId == slotId && slots.front().materialAssetId == materialId;
    };
    CUE_EDITOR_CHECK(app->set_material_slot(second, slotId, materialId).has_value() &&
                     app->undo().has_value() && editor_object(*app, second).materialSlotOverrides.empty() &&
                     app->redo().has_value() && matchesSlot(editor_object(*app, second)));
    CUE_EDITOR_CHECK(app->save_scene(files, scenePath).has_value() &&
                     app->create_prefab(files, prefabPath, second).has_value());
    const auto prefab = Prefab::load(files, prefabPath);
    CUE_EDITOR_CHECK(prefab.has_value());
    const auto &prefabObject = prefab.try_value()->objects().descriptor().objects.front();
    CUE_EDITOR_CHECK(matchesSlot(prefabObject) &&
                     files.entries.at(prefabPath.utf8()).text.starts_with("prefabVersion=6\n"));
    CUE_EDITOR_CHECK(app->open_scene(files, scenePath).has_value() &&
                     editor_object(*app, first).materialSlotOverrides.empty() &&
                     matchesSlot(editor_object(*app, second)));
    CUE_EDITOR_CHECK(app->set_material_slot(second, slotId, {}).has_value() &&
                     editor_object(*app, second).materialSlotOverrides.empty());
    return 0;
}

/// @brief 分割 Mesh の一括配置、履歴、保存と、再取り込み時の配置保全を確認する
static int test_model_scene_placement()
{
    using namespace cue;
    using namespace cue::tests;
    const std::array parts{EditorMeshGroupPart{"Frame", "f462132f-62a8-41bf-bcf8-ad334d932ead"},
                           EditorMeshGroupPart{"Panels", "76b9622a-7c52-4dc4-a13c-57ec70b50ed4"}};
    unsigned ids = 0;
    bool failWorld = false;
    auto app = editor_value(EditorApplication::create(std::nullopt, editor_config(ids, &failWorld)));
    const auto original = editor_value(app->document().scene().serialize());
    const auto revision = app->document().revision();

    failWorld = true;
    CUE_EDITOR_CHECK(!app->place_mesh_group("Building", parts).has_value());
    CUE_EDITOR_CHECK(app->document().revision() == revision && !app->document().can_undo() &&
                     editor_value(app->document().scene().serialize()) == original);
    failWorld = false;

    auto placed = app->place_mesh_group("Building", parts);
    CUE_EDITOR_CHECK(placed.has_value() && *placed.try_value() && app->document().can_undo());
    const std::string rootId(app->document().selected_object_id());
    const auto matchesPlacement = [&]
    {
        const auto &objects = app->document().scene().descriptor().objects;
        return objects.size() == 4 && objects[1].objectId == rootId && objects[1].name == "Building" &&
               objects[1].transform && !objects[1].parentObjectId && !objects[1].mesh &&
               objects[2].parentObjectId == rootId && objects[2].name == parts[0].name &&
               objects[2].mesh && objects[2].mesh->assetId == parts[0].meshId &&
               objects[3].parentObjectId == rootId && objects[3].name == parts[1].name &&
               objects[3].mesh && objects[3].mesh->assetId == parts[1].meshId;
    };
    CUE_EDITOR_CHECK(matchesPlacement());
    auto reimported = app->place_mesh_group("Building", parts);
    CUE_EDITOR_CHECK(reimported.has_value() && !*reimported.try_value() && matchesPlacement());
    CUE_EDITOR_CHECK(app->undo().has_value() && !app->document().can_undo() &&
                     editor_value(app->document().scene().serialize()) == original);
    CUE_EDITOR_CHECK(app->redo().has_value() && matchesPlacement() && app->document().selected_object_id() == rootId);

    EditorMemoryFiles files;
    const auto path = editor_value(Path::create("/Content/Scenes/Imported.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, path).has_value() && app->open_scene(files, path).has_value());
    CUE_EDITOR_CHECK(matchesPlacement());

    // 共有 Model の Node を個別編集しても、親の姿勢と二つの範囲参照を保持する
    const std::string modelId = "66931ed0-7446-49cf-9a51-b83a05e3deb9";
    const std::array nodes{EditorMeshGroupNode{"Facade", {}, {{2.0f, 0, 0}}, {{modelId, 0}}},
                           EditorMeshGroupNode{"Door", 0, {{0, 0, 1.0f}}, {{modelId, 1}}}};
    auto placedNodes = app->place_mesh_nodes("Editable Building", nodes);
    CUE_EDITOR_CHECK(placedNodes.has_value() && *placedNodes.try_value());
    const auto &objects = app->document().scene().descriptor().objects;
    CUE_EDITOR_CHECK(objects.size() == 7 && objects[6].parentObjectId == objects[5].objectId);
    const auto facadeId = objects[5].objectId;
    const auto doorId = objects[6].objectId;
    CUE_EDITOR_CHECK(app->set_transform(doorId, {{0, 0, 3.0f}}).has_value());
    CUE_EDITOR_CHECK(app->save_scene(files, path).has_value() && app->open_scene(files, path).has_value());
    const auto &reloaded = app->document().scene().descriptor().objects;
    CUE_EDITOR_CHECK(reloaded[5].mesh->modelMeshIndex == 0 && reloaded[6].mesh->modelMeshIndex == 1);
    CUE_EDITOR_CHECK((editor_value(app->read_preview_world_pose(facadeId)).position == math::float3{2.0f, 0, 0}));
    CUE_EDITOR_CHECK((editor_value(app->read_preview_world_pose(doorId)).position == math::float3{2.0f, 0, 3.0f}));
    return 0;
}

#ifdef _WIN32
/// @brief 実ファイルに保存後、履歴のない新しい Document で編集結果全体を照合する
static int save_and_reopen_sample(cue::EditorApplication &a_app, cue::IFileSystem &a_files, const cue::Path &a_path)
{
    const auto expected = a_app.document().scene().serialize();
    CUE_EDITOR_CHECK(expected.has_value());
    CUE_EDITOR_CHECK(a_app.save_scene(a_files, a_path).has_value() && !a_app.document().is_dirty());
    CUE_EDITOR_CHECK(a_app.open_scene(a_files, a_path).has_value());
    CUE_EDITOR_CHECK(!a_app.document().is_dirty() && !a_app.document().can_undo() && !a_app.document().can_redo());
    const auto actual = a_app.document().scene().serialize();
    CUE_EDITOR_CHECK(actual.has_value() && *actual.try_value() == *expected.try_value());
    return 0;
}

/// @brief 共有定義の表示名だけを編集し、両方の Object が履歴操作と読込後も同じ定義を参照することを確認する
static int prepare_controller_sample(cue::EditorApplication &a_app, cue::IFileSystem &a_files, const cue::Path &a_path)
{
    using namespace cue;
    constexpr auto first = "9c96c28a-6ba5-42ce-a486-d4011357cffd";
    constexpr auto second = "ba52032f-9844-4fe1-9cf5-36c242db8eae";
    const auto controller = [&](std::string_view a_id) -> std::shared_ptr<const AnimationController>
    {
        const auto &objects = a_app.document().scene().descriptor().objects;
        const auto found = std::ranges::find(objects, a_id, &SceneObjectDescriptor::objectId);
        return found != objects.end() && found->mesh ? found->mesh->controller : nullptr;
    };
    const auto shares = [&](const AnimationController &a_expected)
    {
        const auto current = controller(first);
        return current && current == controller(second) && *current == a_expected;
    };
    const auto original = controller(first);
    CUE_EDITOR_CHECK(original && shares(*original));
    auto edit = std::make_shared<AnimationController>(*original);
    edit->name = original->name == "Motion (Editor)" ? "Motion (Editor 2)" : "Motion (Editor)";
    CUE_EDITOR_CHECK(a_app.set_animation_controller(first, edit).has_value());
    CUE_EDITOR_CHECK(a_app.document().is_dirty() && shares(*edit));
    CUE_EDITOR_CHECK(a_app.undo().has_value() && !a_app.document().is_dirty() && shares(*original));
    CUE_EDITOR_CHECK(a_app.redo().has_value() && a_app.document().is_dirty() && shares(*edit));
    CUE_EDITOR_CHECK(save_and_reopen_sample(a_app, a_files, a_path) == 0);
    CUE_EDITOR_CHECK(shares(*edit));
    return 0;
}

/// @brief Bridge の保存済みタイルが再読込した形状と一致し、追加の再構築なしで使えることを確認する
static int prepare_bridge_sample(cue::EditorApplication &a_app, cue::IFileSystem &a_files, const cue::Path &a_path)
{
    using namespace cue;
    const auto bake = bake_scene_navigation(a_app.document().scene().descriptor());
    CUE_EDITOR_CHECK(bake.has_value() && !bake.try_value()->empty());
    CUE_EDITOR_CHECK(a_app.set_navigation_bake(*bake.try_value()).has_value());
    CUE_EDITOR_CHECK(save_and_reopen_sample(a_app, a_files, a_path) == 0);
    const auto &scene = a_app.document().scene().descriptor();
    CUE_EDITOR_CHECK(scene.navigationBake == *bake.try_value());
    const auto profile = navigation_bake_profile(scene);
    const auto geometry = collect_navigation_geometry(scene, profile.connectionGroup);
    CUE_EDITOR_CHECK(geometry.has_value());
    auto restored = Navigation::from_bake(scene.navigationBake, *geometry.try_value(), profile);
    CUE_EDITOR_CHECK(restored.has_value() && (*restored.try_value())->rebuilt_tiles() == 0);
    return 0;
}

/// @brief 呼出側が用意したコピーを開き、対象サンプルのファイル名と Scene ID が一致した場合だけ編集する
static int prepare_sample(std::wstring_view a_file)
{
    using namespace cue;
    const auto utf8 = utf16_to_utf8(a_file);
    CUE_EDITOR_CHECK(utf8.has_value());
    const auto path = Path::create(*utf8.try_value());
    CUE_EDITOR_CHECK(path.has_value() && path.try_value()->is_absolute());
    const auto &file = *path.try_value();
    auto files = create_windows_file_system();
    CUE_EDITOR_CHECK(files.has_value());
    unsigned ids = 0;
    auto config = tests::editor_config(ids);
    config.contentRoot = file.parent().parent();
    auto created = EditorApplication::create(std::nullopt, std::move(config));
    CUE_EDITOR_CHECK(created.has_value());
    auto app = created.take_value();
    CUE_EDITOR_CHECK(app->open_scene(**files.try_value(), file).has_value());
    const auto &id = app->document().scene().descriptor().sceneId;
    if (file.filename() == "Room.cuescene" && id == "00222000-2222-4022-a222-000002222000")
    {
        // 実際の Editor の操作経路で可変速の試験 Scene を作り、同じコピーを Play と App に渡す
        constexpr auto k_rail = "9a00d731-7759-424c-9ade-fd086d624551";
        auto rail = default_editor_spline();
        rail.isClosed = true;
        rail.points = {{{0, 0, 0}}, {{0, 0, 3}}};
        rail.points[0].speed = 6;
        rail.points[1].speed = 3;
        rail.motion = {true, {{"Gate", 2}}};
        CUE_EDITOR_CHECK(app->set_component_values(k_rail, rail).has_value());
        constexpr auto k_camera = "00222000-2222-4022-a222-000002222001";
        auto camera = *tests::editor_object(*app, k_camera).camera;
        camera.rail = SceneCameraRail{k_rail, {}, {0.75f, 0.75f, {0, 1, 0}, true, 30}};
        CUE_EDITOR_CHECK(app->set_component_values(k_camera, camera).has_value());
        CUE_EDITOR_CHECK(app->save_scene(**files.try_value(), file).has_value());
        CUE_EDITOR_CHECK(app->open_scene(**files.try_value(), file).has_value());
        CUE_EDITOR_CHECK(tests::editor_object(*app, k_rail).spline == rail);
        CUE_EDITOR_CHECK(tests::editor_object(*app, k_camera).camera == camera);
        return 0;
    }
    if (file.filename() == "Pool.cuescene" && id == "330a1000-a0b1-4c25-86d9-000000000001")
    {
        // Inspector と同じ変更入口で Prefab の再割当と数値設定の履歴を検査する
        constexpr auto k_spawner = "330a1000-a0b1-4c25-86d9-000000000002";
        constexpr auto k_script = "330a1000-a0b1-4c25-86d9-000000000003";
        const ScriptTypeDescriptor type{"sample.PodSpawner", "Prefab Pool", 1,
            {{"pod", "Prefab", ScriptPropertyKind::Prefab}, {"initial", "Initial capacity", ScriptPropertyKind::Number, 2},
             {"growth", "Growth", ScriptPropertyKind::Number, 2}, {"maximum", "Max capacity", ScriptPropertyKind::Number, 4}}};
        const std::vector<ScriptPropertyValue> values{
            {"pod", ScriptPropertyKind::Prefab, 0, false, "330a1000-a0b1-4c25-86d9-000000000010"},
            {"initial", ScriptPropertyKind::Number, 1}, {"growth", ScriptPropertyKind::Number, 1},
            {"maximum", ScriptPropertyKind::Number, 2}};
        CUE_EDITOR_CHECK(app->set_script_values(k_spawner, k_script, type, std::nullopt).has_value());
        CUE_EDITOR_CHECK(app->set_script_values(k_spawner, k_script, type,
                                                 std::span<const ScriptPropertyValue>(values)).has_value());
        CUE_EDITOR_CHECK(app->undo().has_value() && app->redo().has_value());
        return save_and_reopen_sample(*app, **files.try_value(), file);
    }
    if (file.filename() == "Aim.cuescene" && id == "327a1000-a0b1-4c25-86d9-000000000001")
    {
        // レールと標的の移動範囲、遮蔽物の位置を Inspector と同じ編集経路で決める
        auto path = default_editor_spline();
        path.isClosed = true;
        path.points = {{{-0.35f, 1, 8}}, {{0.35f, 1, 8}}};
        path.points[0].speed = path.points[1].speed = 0.35f;
        path.motion = {true, {}};
        CUE_EDITOR_CHECK(app->set_component_values("327a1000-a0b1-4c25-86d9-000000000004", path).has_value());
        path.points = {{{0, 1, 0}}, {{11, 1, 0}}};
        path.points[0].speed = path.points[1].speed = 11;
        CUE_EDITOR_CHECK(app->set_component_values("327a1000-a0b1-4c25-86d9-000000000005", path).has_value());
        constexpr auto k_target = "327a1000-a0b1-4c25-86d9-000000000006";
        auto target = *tests::editor_object(*app, k_target).transform;
        target.position = {0, 1, 0};
        CUE_EDITOR_CHECK(app->set_transform(k_target, target).has_value());
        constexpr auto k_cover = "327a1000-a0b1-4c25-86d9-000000000007";
        auto cover = *tests::editor_object(*app, k_cover).transform;
        cover.position = {2, 1, 3};
        CUE_EDITOR_CHECK(app->set_transform(k_cover, cover).has_value());
        cover.position = {0, 1, 3};
        CUE_EDITOR_CHECK(app->set_transform(k_cover, cover).has_value());
        return save_and_reopen_sample(*app, **files.try_value(), file);
    }
    if (file.filename() == "Controller.cuescene" && id == "289f302e-930a-4176-aa9c-515edfdaba1a")
    {
        return prepare_controller_sample(*app, **files.try_value(), file);
    }
    CUE_EDITOR_CHECK(file.filename() == "Bridge.cuescene" && id == "809bd940-ef9a-438b-b544-001220220001");
    return prepare_bridge_sample(*app, **files.try_value(), file);
}
#endif

/// @brief Scene 操作・Preview の同一性・失敗時維持と Owner Thread を検証する
#ifdef _WIN32
int wmain(int a_count, wchar_t **a_arguments)
{
    if (a_count == 3 && std::wstring_view(a_arguments[1]) == L"--prepare-sample")
    {
        return prepare_sample(a_arguments[2]);
    }
    CUE_EDITOR_CHECK(a_count == 1);
#else
int main()
{
#endif
    using namespace cue;
    using namespace cue::tests;
    CUE_EDITOR_CHECK(test_shared_animation_edit() == 0);
    CUE_EDITOR_CHECK(test_navigation_bake() == 0);
    CUE_EDITOR_CHECK(test_navigation_authoring() == 0);
    CUE_EDITOR_CHECK(test_spline_authoring() == 0);
    CUE_EDITOR_CHECK(test_timeline_references() == 0);
    CUE_EDITOR_CHECK(test_timeline_authoring() == 0);
    CUE_EDITOR_CHECK(test_game_ui_authoring() == 0);
    CUE_EDITOR_CHECK(test_add_components() == 0);
    CUE_EDITOR_CHECK(test_component_values() == 0);
    CUE_EDITOR_CHECK(test_physics_components() == 0);
    CUE_EDITOR_CHECK(test_scene_lighting() == 0);
    CUE_EDITOR_CHECK(test_scene_skybox() == 0);
    CUE_EDITOR_CHECK(test_directional_shadow_caster() == 0);
    CUE_EDITOR_CHECK(test_spot_light_component() == 0);
    CUE_EDITOR_CHECK(test_spot_shadow_caster() == 0);
    CUE_EDITOR_CHECK(test_animation_marker_edits() == 0);
    CUE_EDITOR_CHECK(test_audio_source() == 0);
    CUE_EDITOR_CHECK(test_prefab_authoring() == 0);
    CUE_EDITOR_CHECK(test_prefab_links() == 0);
    CUE_EDITOR_CHECK(test_prefab_update() == 0);
    CUE_EDITOR_CHECK(test_prefab_overrides() == 0);
    CUE_EDITOR_CHECK(test_nested_prefab() == 0);
    CUE_EDITOR_CHECK(test_prefab_variant() == 0);
    CUE_EDITOR_CHECK(test_material_slots() == 0);
    CUE_EDITOR_CHECK(test_model_scene_placement() == 0);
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
    // Mesh のない Object に Decal を追加し、保存・再読込と履歴の両方で投影の区別を保つ
    CUE_EDITOR_CHECK(!app->set_material(first, firstMaterial, true).has_value());
    CUE_EDITOR_CHECK(app->set_material(cameraId, firstMaterial, true).has_value());
    const auto decalFile = editor_value(Path::create("/Content/Scenes/Projector.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, decalFile).has_value());
    auto projector = Scene::load(files, decalFile);
    CUE_EDITOR_CHECK(projector.has_value() && projector.try_value()->descriptor().formatVersion == 23);
    const auto &projection = projector.try_value()->descriptor().objects.front().material;
    CUE_EDITOR_CHECK(projection && projection->isDecal && projection->assetId == firstMaterial);
    auto projected = app->preview_snapshot();
    CUE_EDITOR_CHECK(projected.has_value() && projected.try_value()->objects.size() == 2 &&
                     projected.try_value()->decals.size() == 1 && projected.try_value()->decals[0].materialId == firstMaterial);
    CUE_EDITOR_CHECK(app->undo().has_value() && !editor_object(*app, cameraId).material);
    CUE_EDITOR_CHECK(app->redo().has_value() && editor_object(*app, cameraId).material->isDecal);
    CUE_EDITOR_CHECK(app->undo().has_value() && app->save_scene(files, saveFile).has_value());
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
    // 部分木操作が終わった後は再利用用のページだけが残る
    const auto stats = cpu_memory_statistics(CpuMemoryUse::Editor);
    CUE_EDITOR_CHECK(stats.peakAllocatedBytes > 0 && stats.allocatedBytes == stats.retainedBytes);
    trim_cpu_memory(CpuMemoryUse::Editor);
    CUE_EDITOR_CHECK(cpu_memory_statistics(CpuMemoryUse::Editor).allocatedBytes == 0);
    return 0;
}

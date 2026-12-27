#include <Editor/EditorApplication.h>

#include <array>
#include <cstdio>
#include <limits>
#include <thread>
#include <utility>

#include "EditorTestSupport.h"

#include <Assets/EffectAsset.h>
#include <Foundation/CpuMemory.h>
#include <Scene/Prefab.h>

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
    const auto sceneFile = editor_value(Path::create("/Content/Scenes/Lighting.cuescene"));
    CUE_EDITOR_CHECK(app->save_scene(files, sceneFile).has_value());
    CUE_EDITOR_CHECK(app->open_scene(files, sceneFile).has_value() && !app->document().is_dirty());
    CUE_EDITOR_CHECK(editor_object(*app, objectId).pointLight == point);
    CUE_EDITOR_CHECK(app->document().scene().descriptor().ambientLight == ambient);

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
    CUE_EDITOR_CHECK(sceneText.starts_with("formatVersion=7\n"));
    // 配置元を持つ Scene を旧形式として読めると、対応 Reader の判定と保存形式が食い違う
    auto oldVersion = sceneText;
    oldVersion[std::string_view("formatVersion=").size()] = '6';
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

/// @brief Scene 操作・Preview の同一性・失敗時維持と Owner Thread を検証する
int main()
{
    using namespace cue;
    using namespace cue::tests;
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

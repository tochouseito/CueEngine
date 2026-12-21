#include "SceneViewDebug.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <Assets/MeshData.h>

namespace
{
using namespace cue;

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Editor Scene View debug:%d: %s\n", __LINE__, #__VA_ARGS__);                            \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

/// @brief 親の拡縮と回転を含む選択 Object に Bounds と輪郭が追従することを確認する
bool verify_selected_mesh()
{
    SceneDescriptor descriptor;
    descriptor.sceneId = "f1000000-0000-4000-8000-000000000001";
    descriptor.name = "Debug View";
    SceneObjectDescriptor parent;
    parent.objectId = "f1000000-0000-4000-8000-000000000002";
    parent.name = "Parent";
    parent.transform->position = {3, 2, 0};
    parent.transform->scale = {2, 3, 1};
    auto rotation = math::rotation_euler_xyz(math::float3{0, 0, math::degrees_to_radians(90.0f)});
    CHECK(rotation.has_value());
    parent.transform->rotation = rotation.take_value();
    SceneObjectDescriptor child;
    child.objectId = "f1000000-0000-4000-8000-000000000003";
    child.name = "Child";
    child.parentObjectId = parent.objectId;
    child.transform->position.x = 1;
    child.mesh.emplace();
    descriptor.objects = {child, parent};
    auto scene = Scene::create(std::move(descriptor));
    CHECK(scene.has_value());
    const auto &value = *scene.try_value();
    auto selected = scene_view_selected_object(value.descriptor(), value.parents(), child.objectId);
    CHECK(selected && selected->selection.objectId == child.objectId);
    const auto &world = selected->selection.world;
    CHECK(math::nearly_equal(world.values[3][0], 3.0f) && math::nearly_equal(world.values[3][1], 4.0f));

    SceneRenderSnapshot frame;
    frame.objects.push_back({world, std::string(k_cubeMeshId)});
    frame.objects.push_back({world, std::string(k_cubeMeshId)});
    frame.objectIds = {parent.objectId, child.objectId};
    SceneRenderViews views;
    auto built = build_scene_view_debug(views, frame, {&value.descriptor(), value.parents(), child.objectId},
                                       {}, {3, 2, 5}, 2);
    CHECK(built.has_value() && views.outlinedObject == 1);
    CHECK(views.debugLines.size() == 203 + 3 + 12);
    CHECK(std::ranges::any_of(views.debugLines, [](const SceneDebugLine &a_line)
    {
        return a_line.start == math::float3{0, 0, 0} && a_line.end == math::float3{0, 3, 0};
    }));
    return true;
}

/// @brief Camera の表示行列が Scene View の寸法と対応することを確認する
bool verify_camera_aspect()
{
    const auto camera = scene_view_debug_camera({{0, 2, 3}}, 2.0f);
    CHECK(camera && camera->view.values[3][1] == -2.0f);
    CHECK(math::nearly_equal(camera->projection.values[0][0] * 2.0f, camera->projection.values[1][1]));
    CHECK(!scene_view_debug_camera({}, 0));
    return true;
}

/// @brief 非選択時も視錐台を表示し、選択色と Camera の Scale に依存しない投影寸法を確認する
bool verify_camera_frustum()
{
    SceneDescriptor scene;
    SceneObjectDescriptor camera;
    camera.objectId = "camera";
    camera.name = "Camera";
    camera.transform->position = {3, 2, 1};
    camera.transform->scale = {2, 3, 4};
    camera.camera.emplace();
    camera.camera->verticalFovRadians = math::degrees_to_radians(90.0f);
    camera.camera->nearClip = 0.5f;
    camera.camera->farClip = 1000.0f;
    scene.objects.push_back(camera);
    const auto object = scene_view_debug_object(scene, {}, 0);
    CHECK(object);
    const auto marker = scene_view_camera_marker(*object, 2.0f);
    CHECK(marker.objectId == camera.objectId && marker.position == camera.transform->position && marker.frustumCorners);
    const auto &corners = *marker.frustumCorners;
    CHECK(math::nearly_equal(corners[0].x, 2.0f) && math::nearly_equal(corners[0].y, 1.5f) &&
          math::nearly_equal(corners[0].z, 0.5f));
    CHECK(math::nearly_equal(corners[4].x, -7.0f) && math::nearly_equal(corners[4].z, -4.0f));

    SceneRenderViews unselected;
    SceneRenderViews selected;
    CHECK(build_scene_view_debug(unselected, {}, {&scene, {}, {}}, {}, {}, 2.0f).has_value());
    CHECK(build_scene_view_debug(selected, {}, {&scene, {}, camera.objectId}, {}, {}, 2.0f).has_value());
    CHECK(unselected.debugLines.size() == 203 + 16 && selected.debugLines.size() == 203 + 3 + 16);
    CHECK(unselected.debugLines.back().start == marker.position && unselected.debugLines.back().end == corners[3]);
    CHECK(unselected.debugLines.back().color != selected.debugLines.back().color);
    return true;
}

/// @brief 親の回転だけが照射方向に反映され、選択時も矢印が重複しないことを確かめる
bool verify_directional_light_arrow()
{
    SceneDescriptor scene;
    SceneObjectDescriptor parent;
    parent.objectId = "parent";
    const auto turn = math::rotation_axis_angle(math::float3{0, 1, 0}, math::degrees_to_radians(90.0f));
    CHECK(turn.has_value());
    parent.transform = math::floatTransform{{3, 2, 1}, *turn.try_value(), {2, 3, -4}};
    SceneObjectDescriptor sun;
    sun.objectId = "sun";
    sun.transform = math::floatTransform{{0, 1, 0}, {}, {5, 6, 7}};
    sun.directionalLight.emplace();
    scene.objects = {sun, parent};
    const std::array<std::optional<std::size_t>, 2> parents{1, std::nullopt};

    SceneRenderViews unselected;
    SceneRenderViews selected;
    constexpr math::float3 k_editCamera{3, 5, 6};
    CHECK(build_scene_view_debug(unselected, {}, {&scene, parents, {}}, {}, k_editCamera, 2.0f).has_value());
    CHECK(build_scene_view_debug(selected, {}, {&scene, parents, sun.objectId}, {}, k_editCamera, 2.0f).has_value());
    CHECK(unselected.debugLines.size() == 203 + 5 && selected.debugLines.size() == 203 + 3 + 5);
    const auto &shaft = unselected.debugLines[203];
    CHECK(shaft.start == math::float3{3, 5, 1});
    CHECK(math::nearly_equal(shaft.end.x, 2.0f) && math::nearly_equal(shaft.end.y, 5.0f) &&
          math::nearly_equal(shaft.end.z, 1.0f));
    for (const auto &line : std::span{unselected.debugLines}.last(4))
    {
        CHECK(line.end == shaft.end && line.start.x > shaft.end.x);
    }
    const auto &selectedShaft = selected.debugLines[203 + 3];
    CHECK(selectedShaft.start == shaft.start && selectedShaft.end == shaft.end && selectedShaft.color != shaft.color);
    return true;
}

/// @brief 拡縮した親の下でも、回転と半角・到達距離に合った二重の輪を表示する
bool verify_spot_light_cone()
{
    SceneDescriptor scene;
    SceneObjectDescriptor parent;
    parent.objectId = "parent";
    const auto turn = math::rotation_axis_angle(math::float3{0, 1, 0}, math::degrees_to_radians(90.0f));
    CHECK(turn.has_value());
    parent.transform = math::floatTransform{{3, 2, 1}, *turn.try_value(), {2, 3, -4}};
    SceneObjectDescriptor lamp;
    lamp.objectId = "lamp";
    lamp.transform = math::floatTransform{{0, 1, 0}, {}, {5, 6, 7}};
    lamp.spotLight.emplace();
    scene.objects = {lamp, parent};
    const std::array<std::optional<std::size_t>, 2> parents{1, std::nullopt};

    SceneRenderViews unselected;
    SceneRenderViews selected;
    CHECK(build_scene_view_debug(unselected, {}, {&scene, parents, {}}, {}, {3, 5, 6}, 2.0f).has_value());
    CHECK(build_scene_view_debug(selected, {}, {&scene, parents, lamp.objectId}, {}, {3, 5, 6}, 2.0f).has_value());
    constexpr std::size_t k_gridLines = 203;
    const auto cone = std::span{unselected.debugLines}.subspan(k_gridLines);
    CHECK(cone.size() > 5 && selected.debugLines.size() == unselected.debugLines.size() + 3);
    const auto &shaft = cone.front();
    constexpr math::float3 k_origin{3, 5, 1};
    constexpr math::float3 k_forward{-1, 0, 0};
    const auto range = lamp.spotLight->range;
    CHECK(shaft.start == k_origin && math::nearly_equal(shaft.end, k_origin + k_forward * range));
    CHECK(selected.debugLines[k_gridLines + 3].color != shaft.color);
    const auto onRing = [&](float a_angleDegrees)
    {
        const auto axial = range * std::cos(math::degrees_to_radians(a_angleDegrees));
        return std::ranges::any_of(cone, [&](const SceneDebugLine &a_line)
        {
            const auto radial = a_line.end - k_origin;
            return math::nearly_equal(math::length(radial), range) &&
                   math::nearly_equal(math::dot(radial, k_forward), axial);
        });
    };
    CHECK(onRing(lamp.spotLight->innerAngleDegrees) && onRing(lamp.spotLight->outerAngleDegrees));
    return true;
}

/// @brief 重なった Mesh は座標順や登録順によらず最前面を選び、背景では選択を解除する
bool verify_scene_picking()
{
    const auto camera = scene_view_debug_camera({}, 2.0f);
    CHECK(camera);
    SceneRenderSnapshot frame;
    const auto farCube = math::floatTransform{{0, 0, -8}}.to_matrix();
    const auto nearCube = math::floatTransform{{0, 0, -3}, {}, {0.5f, 2, 1}}.to_matrix();
    const auto behindCamera = math::floatTransform{{0, 0, 3}}.to_matrix();
    const auto singular = math::floatTransform{{0, 0, -1}, {}, {1, 1, 0}}.to_matrix();
    CHECK(farCube.has_value() && nearCube.has_value() && behindCamera.has_value() && singular.has_value());
    frame.objects = {{*farCube.try_value(), std::string(k_cubeMeshId)},
                     {*nearCube.try_value(), std::string(k_cubeMeshId)},
                     {*behindCamera.try_value(), std::string(k_cubeMeshId)},
                     {*singular.try_value(), std::string(k_cubeMeshId)}};
    frame.objectIds = {"far", "near", "behind", "singular"};
    std::optional<EditorSceneViewSurface> hit;
    CHECK(pick_scene_view_object(frame, *camera, {}, {}, {}, &hit) == "near");
    CHECK(hit && math::nearly_equal(hit->position.z, -2.5f) && math::nearly_equal(hit->normal.z, 1.0f));
    ScenePickQuery query;
    CHECK(!scene_pick_surface(*camera, query));
    query.objectIndex = 1;
    const auto projected = math::transform_point(hit->position, camera->projection);
    CHECK(projected.has_value());
    query.depth = projected.try_value()->z;
    const auto surface = scene_pick_surface(*camera, query);
    CHECK(surface && std::abs(surface->position.z + 2.5f) < 0.0001f && math::nearly_equal(surface->normal.z, 1.0f));
    CHECK(pick_scene_view_object(frame, *camera, {}, {}, "camera") == "near");
    std::ranges::reverse(frame.objects);
    std::ranges::reverse(frame.objectIds);
    CHECK(pick_scene_view_object(frame, *camera, {}, {}) == "near");
    CHECK(pick_scene_view_object(frame, *camera, {0.95f, 0.95f}, {}) == "");
    CHECK(pick_scene_view_object(frame, *camera, {0.95f, 0.95f}, {}, "camera", &hit) == "camera");
    CHECK(!hit);
    CHECK(!pick_scene_view_object(frame, *camera, {1.01f, 0}, {}));
    frame.objectIds.pop_back();
    CHECK(!pick_scene_view_object(frame, *camera, {}, {}));
    return true;
}

/// @brief 離れた位置に移動した Scene Camera でも正面の Mesh を選べることを確認する
bool verify_translated_camera_picking()
{
    const auto camera = scene_view_debug_camera({{20, 33, 125}}, 16.0f / 9.0f);
    const auto cube = math::floatTransform{{20, 33, 122}}.to_matrix();
    CHECK(camera && cube.has_value());
    SceneRenderSnapshot frame;
    frame.objects.push_back({*cube.try_value(), std::string(k_cubeMeshId)});
    frame.objectIds.push_back("cube");
    std::optional<EditorSceneViewSurface> hit;
    CHECK(pick_scene_view_object(frame, *camera, {}, {}, {}, &hit) == "cube");
    CHECK(hit && math::nearly_equal(hit->position.x, 20.0f) && math::nearly_equal(hit->position.y, 33.0f) &&
          math::nearly_equal(hit->position.z, 122.5f) && math::nearly_equal(hit->normal.z, 1.0f));
    return true;
}

/// @brief 32 bit Index の Mesh の空白、裏面、負 Scale による表裏反転を判定する
bool verify_scene_triangle_picking()
{
    const auto camera = scene_view_debug_camera({}, 1.0f);
    CHECK(camera);
    MeshDescriptor triangle;
    triangle.positions = {{-1, -1, 0}, {1, -1, 0}, {-1, 1, 0}};
    triangle.indices = std::vector<std::uint32_t>{0, 1, 2};
    auto mesh = MeshData::create(std::move(triangle));
    CHECK(mesh.has_value());
    const SceneMeshDesc asset{"triangle", std::make_shared<MeshData>(mesh.take_value())};
    const auto bounds = collect_scene_view_bounds(std::span{&asset, 1});
    const auto world = math::floatTransform{{0, 0, -3}}.to_matrix();
    const auto mirrored = math::floatTransform{{0, 0, -3}, {}, {-1, 1, 1}}.to_matrix();
    CHECK(world.has_value() && mirrored.has_value());
    SceneRenderSnapshot frame;
    frame.objects = {{*world.try_value(), asset.assetId}};
    frame.objectIds = {"front"};
    CHECK(pick_scene_view_object(frame, *camera, {-0.25f, -0.25f}, bounds) == "front");
    CHECK(pick_scene_view_object(frame, *camera, {0.25f, 0.25f}, bounds) == "");
    frame.objects[0].world = *mirrored.try_value();
    CHECK(pick_scene_view_object(frame, *camera, {0.25f, -0.25f}, bounds) == "");
    return true;
}

/// @brief 同じ Geometry を参照する Node のうち、その Node の Index 範囲へだけ Ray を当てる
bool verify_shared_model_picking()
{
    const auto camera = scene_view_debug_camera({}, 1.0f);
    CHECK(camera);
    MeshDescriptor geometry;
    geometry.positions = {{-1, -1, 0}, {1, -1, 0}, {-1, 1, 0}, {3, -1, 0}, {5, -1, 0}, {3, 1, 0}};
    geometry.indices = std::vector<std::uint16_t>{0, 1, 2, 3, 4, 5};
    auto mesh = MeshData::create(std::move(geometry));
    CHECK(mesh.has_value());
    const SceneMeshDesc asset{"node-model", std::make_shared<MeshData>(mesh.take_value()),
                              {{0, 3, "default", {}}, {3, 3, "default", {}}}, {{0, 1, 0, 3}, {1, 1, 3, 3}}};
    const auto bounds = collect_scene_view_bounds(std::span{&asset, 1});
    SceneRenderSnapshot frame;
    frame.objects = {{math::translation_matrix(math::float3{0, 0, -2}), asset.assetId},
                     {math::translation_matrix(math::float3{0, 0, -3}), asset.assetId}};
    frame.objects[0].modelMeshIndex = 1;
    frame.objects[1].modelMeshIndex = 0;
    frame.objectIds = {"right", "left"};
    CHECK(pick_scene_view_object(frame, *camera, {-0.25f, -0.25f}, bounds) == "left");
    frame.objects[0].world = math::translation_matrix(math::float3{-4, 0, -2});
    CHECK(pick_scene_view_object(frame, *camera, {-0.25f, -0.25f}, bounds) == "right");
    return true;
}
} // namespace

/// @brief 描画準備を Window なしで検証する
int main()
{
    return verify_selected_mesh() && verify_camera_aspect() && verify_camera_frustum() &&
                   verify_directional_light_arrow() && verify_spot_light_cone() && verify_scene_picking() &&
                   verify_translated_camera_picking() &&
                   verify_scene_triangle_picking() && verify_shared_model_picking()
        ? 0 : 1;
}

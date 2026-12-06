#include "SceneViewDebug.h"

#include <algorithm>
#include <cstdio>
#include <utility>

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
    CHECK(selected && selected->selection.name == "Child");
    const auto &world = selected->selection.world;
    CHECK(math::nearly_equal(world.values[3][0], 3.0f) && math::nearly_equal(world.values[3][1], 4.0f));

    SceneRenderSnapshot frame;
    frame.objects.push_back({world, std::string(k_cubeMeshId)});
    frame.objects.push_back({world, std::string(k_cubeMeshId)});
    frame.objectIds = {parent.objectId, child.objectId};
    SceneRenderViews views;
    auto built = build_scene_view_debug(views, frame, selected, {}, {3, 2, 5}, 2);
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
} // namespace

/// @brief 描画準備を Window なしで検証する
int main()
{
    return verify_selected_mesh() && verify_camera_aspect() ? 0 : 1;
}

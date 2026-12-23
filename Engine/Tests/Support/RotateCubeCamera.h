#pragma once

#include <Scene/Scene.h>

namespace cue::tests
{
/// @brief RotateCube の start が名前で選ぶ Camera を、画面を持たない Play の検証用 Scene にも配置する
inline void add_rotate_cube_camera(SceneDescriptor &a_scene)
{
    auto &camera = a_scene.objects.emplace_back();
    camera.objectId = "35f6ad62-88f0-49dc-b067-f318c116eb61";
    camera.name = "Camera";
    camera.transform.emplace();
    camera.transform->position = {0, 0, 3};
    camera.camera.emplace();
}
} // namespace cue::tests

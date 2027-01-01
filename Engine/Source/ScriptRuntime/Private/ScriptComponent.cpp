#include <ScriptRuntime/ScriptSystem.h>

#include <Runtime/World.h>
#include <Scene/Scene.h>

namespace cue
{
Result<void> attach_scene_scripts(const Scene &a_scene, World &a_world, SceneInstanceHandle a_instance)
{
    for (const auto &object : a_scene.descriptor().objects)
    {
        if (object.scripts.empty())
        {
            continue;
        }
        auto entity = a_world.find_by_id(a_instance, object.objectId);
        if (!entity.has_value())
        {
            return Result<void>::failure(*entity.try_error());
        }
        auto set = ScriptComponent::attach(a_world, *entity.try_value(), object.scripts);
        if (!set.has_value())
        {
            return set;
        }
    }
    return Result<void>::success();
}
} // namespace cue

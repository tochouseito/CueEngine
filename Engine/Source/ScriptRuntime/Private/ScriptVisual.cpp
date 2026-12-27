#include "ScriptVisual.h"

#include <RenderData/RenderScene.h>
#include <Runtime/Components/DirectionalLightComponent.h>
#include <Runtime/Components/LineRendererComponent.h>
#include <Runtime/Components/PointLightComponent.h>
#include <Runtime/Components/SpotLightComponent.h>
#include <Scene/Scene.h>

namespace cue
{
namespace
{
/// @brief 既存の影設定と有効状態を保つため、変更対象のメンバーだけ書く
template <class T, class Apply>
[[nodiscard]] Result<void> edit_component(World &a_world, EntityHandle a_target, Apply a_apply)
{
    auto value = a_world.get_component<T>(a_target);
    if (!value.has_value())
    {
        return Result<void>::failure(*value.try_error());
    }
    if (!*value.try_value())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.visual.component"});
    }
    a_apply(**value.try_value());
    return Result<void>::success();
}
} // namespace

Result<void> apply_visual(World &a_world, EntityHandle a_target, const CueScriptVisual &a_value)
{
    const math::float3 color{a_value.color[0], a_value.color[1], a_value.color[2]};
    constexpr math::float3 k_direction{0, 0, -1};
    switch (a_value.component)
    {
    case CUE_VISUAL_POINT:
        if (is_valid_render_point_light({{}, a_value.range, color, a_value.intensity}))
        {
            return edit_component<PointLightComponent>(a_world, a_target,
                                                       [&](auto &a_point)
                                                       {
                                                           a_point.color = color;
                                                           a_point.intensity = a_value.intensity;
                                                           a_point.range = a_value.range;
                                                       });
        }
        break;
    case CUE_VISUAL_DIRECTIONAL:
        if (is_valid_render_directional_light({k_direction, a_value.intensity, color}))
        {
            return edit_component<DirectionalLightComponent>(a_world, a_target,
                                                             [&](auto &a_light)
                                                             {
                                                                 a_light.color = color;
                                                                 a_light.intensity = a_value.intensity;
                                                             });
        }
        break;
    case CUE_VISUAL_SPOT:
    {
        const auto cone = spot_light_angle_cosines(a_value.inner, a_value.outer);
        if (cone && is_valid_render_spot_light(
                        {{}, a_value.range, color, a_value.intensity, k_direction, cone->outer, cone->inner}))
        {
            return edit_component<SpotLightComponent>(a_world, a_target,
                                                      [&](auto &a_spot)
                                                      {
                                                          a_spot.color = color;
                                                          a_spot.intensity = a_value.intensity;
                                                          a_spot.range = a_value.range;
                                                          a_spot.innerAngleDegrees = a_value.inner;
                                                          a_spot.outerAngleDegrees = a_value.outer;
                                                      });
        }
        break;
    }
    case CUE_VISUAL_LINE:
    {
        const RenderLine local{{a_value.start[0], a_value.start[1], a_value.start[2]},
                               {a_value.end[0], a_value.end[1], a_value.end[2]},
                               {color.x, color.y, color.z, a_value.color[3]}};
        if (is_valid_render_line(local))
        {
            return edit_component<LineRendererComponent>(a_world, a_target,
                                                         [&](auto &a_line) { a_line.local = local; });
        }
        break;
    }
    }
    return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.visual.invalid"});
}
} // namespace cue

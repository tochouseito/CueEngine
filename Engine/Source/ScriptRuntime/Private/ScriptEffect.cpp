#include "ScriptEffect.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>

#include <Foundation/Utf8.h>
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/World.h>
#include <ScriptRuntime/ScriptSystem.h>

namespace cue::script_detail
{
namespace
{
/// @brief 別の Effect Instance や Asset 本体を変更せず、対象の上書き値だけを挿入・解除する
[[nodiscard]] Result<void> write_effect_parameter(EffectComponent &a_effect, CueScriptString a_name, double a_value,
                                                  bool a_clear, const ScriptSceneServices &a_scenes)
{
    constexpr std::size_t k_maxOverrides = 64;
    if (!a_name.data || !a_name.size || a_name.size > 96 || std::abs(a_value) > (std::numeric_limits<float>::max)())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.parameter"});
    }
    const std::string_view name(a_name.data, a_name.size);
    if (!is_valid_utf8_text(name) || name.find_first_of("\r\n") != std::string_view::npos)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.name"});
    }
    if (a_effect.effectAssetId.empty() || !a_scenes.validateEffectParameter)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.effect.definition_unavailable"});
    }
    auto valid = a_scenes.validateEffectParameter(a_effect.effectAssetId, name);
    if (!valid.has_value())
    {
        return valid;
    }
    auto &parameters = a_effect.parameters;
    const auto found = std::ranges::find_if(parameters, [name](const auto &a_item) { return a_item.first == name; });
    if (a_clear)
    {
        if (found != parameters.end())
        {
            parameters.erase(found);
        }
    }
    else if (found != parameters.end())
    {
        found->second = static_cast<float>(a_value);
    }
    else if (parameters.size() >= k_maxOverrides)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.parameter_limit"});
    }
    else
    {
        parameters.emplace_back(name, static_cast<float>(a_value));
    }
    return Result<void>::success();
}
} // namespace

Result<void> control_effect(World &a_world, EntityHandle a_target, std::uint32_t a_action, double a_value,
                            CueScriptString a_name, const ScriptSceneServices &a_scenes)
{
    if (!std::isfinite(a_value))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.value"});
    }
    auto found = a_world.get_component<EffectComponent>(a_target);
    if (!found.has_value())
    {
        return Result<void>::failure(*found.try_error());
    }
    auto &effect = **found.try_value();
    switch (a_action)
    {
    case CUE_SCRIPT_EFFECT_REPLACE:
    case CUE_SCRIPT_EFFECT_CANCEL:
    {
        const bool replace = a_action == CUE_SCRIPT_EFFECT_REPLACE;
        if (!a_scenes.replaceEffect || (replace && (!a_name.data || a_name.size == 0)))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.replace"});
        }
        auto owner = a_world.scene_instance(a_target);
        if (!owner.has_value())
        {
            return Result<void>::failure(*owner.try_error());
        }
        const auto id = replace ? std::string_view(a_name.data, a_name.size) : std::string_view{};
        auto changed = a_scenes.replaceEffect(a_target, *owner.try_value(), id);
        if (!changed.has_value())
        {
            // 依頼自体が失敗しても旧定義は停止しない
            effect.pendingEvents.push_back(EffectEvent::Failed);
        }
        else if (*changed.try_value())
        {
            effect.pendingEvents.push_back(EffectEvent::Cancelled);
        }
        break;
    }
    case CUE_SCRIPT_EFFECT_PLAY:
    case CUE_SCRIPT_EFFECT_STOP:
        if (effect.playOnStart && !effect.effectAssetId.empty())
        {
            effect.pendingEvents.push_back(a_action == CUE_SCRIPT_EFFECT_PLAY ? EffectEvent::Restarted
                                                                               : EffectEvent::Stopped);
        }
        effect.playOnStart = a_action == CUE_SCRIPT_EFFECT_PLAY;
        effect.hasPendingStart = effect.playOnStart;
        effect.ageSeconds = 0;
        ++effect.playbackRevision;
        effect.isPaused = false;
        break;
    case CUE_SCRIPT_EFFECT_PAUSE:
    case CUE_SCRIPT_EFFECT_RESUME:
        effect.isPaused = effect.playOnStart && a_action == CUE_SCRIPT_EFFECT_PAUSE;
        break;
    case CUE_SCRIPT_EFFECT_SEEK:
        // 長時間の Seek でもフレーム単位の精度を失わない範囲に限定する
        if (a_value < 0 || a_value > (std::numeric_limits<std::uint32_t>::max)())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.time"});
        }
        effect.ageSeconds = a_value;
        ++effect.playbackRevision;
        effect.hasPendingStart = false;
        break;
    case CUE_SCRIPT_EFFECT_SPEED:
        if (a_value < 0 || a_value > 64)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.speed"});
        }
        effect.speed = static_cast<float>(a_value);
        break;
    case CUE_SCRIPT_EFFECT_SEED:
        if (a_value < 0 || a_value > (std::numeric_limits<std::uint32_t>::max)() || a_value != std::floor(a_value))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.seed"});
        }
        effect.seed = static_cast<std::uint32_t>(a_value);
        break;
    case CUE_SCRIPT_EFFECT_SET:
    case CUE_SCRIPT_EFFECT_CLEAR:
        return write_effect_parameter(effect, a_name, a_value, a_action == CUE_SCRIPT_EFFECT_CLEAR, a_scenes);
    default:
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.command"});
    }
    return Result<void>::success();
}
} // namespace cue::script_detail

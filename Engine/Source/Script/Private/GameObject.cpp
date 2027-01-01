#include <Script/GameObject.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>

#include <Script/Behaviour.h>
#include <Script/DataTable.h>

namespace cue
{
namespace
{
/// @brief 呼出中の文字列だけを借用する。ABI の長さに収まらない入力は呼出前に拒否する
CueScriptString borrow(std::string_view a_text) noexcept
{
    return {a_text.data(), static_cast<std::uint32_t>(a_text.size())};
}

/// @brief ABI のヒット結果を Script 側の所有値に変換する
[[nodiscard]] Result<std::optional<ScriptRayHit>> cast_result(Result<void> a_status, const CueScriptRayHit &a_hit)
{
    using castResult = Result<std::optional<ScriptRayHit>>;
    if (!a_status.has_value())
    {
        return castResult::failure(*a_status.try_error());
    }
    if (a_hit.entity.world == 0)
    {
        return castResult::success(std::nullopt);
    }
    return castResult::success(ScriptRayHit{a_hit.entity, {a_hit.position[0], a_hit.position[1], a_hit.position[2]},
        {a_hit.normal[0], a_hit.normal[1], a_hit.normal[2]}, a_hit.distance});
}

/// @brief v19 の照会窓口を通して Layer Mask と形状を World へ渡す
[[nodiscard]] Result<std::optional<ScriptRayHit>> query_cast(const CueScriptEngineApi &a_api, CueScriptEntity a_ignored,
                                                            const CueScriptPhysicsCast &a_cast)
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, physics_cast) + sizeof(CueScriptEngineApi::physics_cast);
    if (a_api.structSize < k_fieldEnd || !a_api.physics_cast)
    {
        return Result<std::optional<ScriptRayHit>>::failure({ErrorCategory::InvalidState, "Script.physics_cast.unavailable"});
    }
    CueScriptRayHit hit{};
    auto status = script_result(a_api.physics_cast(a_api.context, a_ignored, &a_cast, &hit));
    return cast_result(std::move(status), hit);
}

/// @brief Engine が借用させた配列を Script のメモリへコピーする
std::uint32_t CUE_SCRIPT_CALL collect_overlap(void *a_output, const CueScriptEntity *a_entities,
                                              std::uint32_t a_count) noexcept
{
    try
    {
        if (a_count != 0)
        {
            static_cast<std::vector<CueScriptEntity> *>(a_output)->assign(a_entities, a_entities + a_count);
        }
        return 1;
    }
    catch (const std::bad_alloc &)
    {
        return 0;
    }
}
/// @brief 旧 ABI の場合は追加された関数ポインタの読み取り自体を避ける
bool has_save_api(const CueScriptEngineApi &a_api) noexcept
{
    constexpr auto k_end = offsetof(CueScriptEngineApi, remove_slot) + sizeof(CueScriptEngineApi::remove_slot);
    return a_api.abiVersion > CUE_SCRIPT_ABI_VERSION_23 && a_api.structSize >= k_end;
}

/// @brief 配列の解放元が DLL 境界を越えないように受取側で所有する
std::uint32_t CUE_SCRIPT_CALL collect_slots(void *a_target, const std::uint32_t *a_slots, std::uint64_t a_count) noexcept
{
    try
    {
        auto &slots = *static_cast<std::vector<std::uint32_t> *>(a_target);
        if (a_count > slots.max_size() || (a_count && !a_slots))
        {
            return 0;
        }
        if (a_count)
        {
            slots.assign(a_slots, a_slots + a_count);
        }
        return 1;
    }
    catch (...)
    {
        return 0;
    }
}

/// @brief 空の保存データでも受取済みにして未保存と区別する
std::uint32_t CUE_SCRIPT_CALL collect_bytes(void *a_target, const void *a_data, std::uint64_t a_count) noexcept
{
    try
    {
        auto &bytes = static_cast<std::optional<std::vector<std::byte>> *>(a_target)->emplace();
        if (a_count > bytes.max_size() || (a_count && !a_data))
        {
            return 0;
        }
        if (a_count)
        {
            const auto *first = static_cast<const std::byte *>(a_data);
            bytes.assign(first, first + a_count);
        }
        return 1;
    }
    catch (...)
    {
        return 0;
    }
}
} // namespace

Result<std::vector<std::uint32_t>> GameObject::list_save_slots() const
{
    using listResult = Result<std::vector<std::uint32_t>>;
    if (!has_save_api(m_api) || !m_api.list_save_slots)
    {
        return listResult::failure({ErrorCategory::InvalidState, "Script.saves.unavailable"});
    }
    std::vector<std::uint32_t> slots;
    auto result = script_result(m_api.list_save_slots(m_api.context, &slots, collect_slots));
    return result.has_value() ? listResult::success(std::move(slots)) : listResult::failure(*result.try_error());
}

Result<std::optional<std::vector<std::byte>>> GameObject::load_slot(std::uint32_t a_slot) const
{
    using loadResult = Result<std::optional<std::vector<std::byte>>>;
    if (!has_save_api(m_api) || !m_api.load_slot)
    {
        return loadResult::failure({ErrorCategory::InvalidState, "Script.saves.unavailable"});
    }
    std::optional<std::vector<std::byte>> bytes;
    auto result = script_result(m_api.load_slot(m_api.context, a_slot, &bytes, collect_bytes));
    return result.has_value() ? loadResult::success(std::move(bytes)) : loadResult::failure(*result.try_error());
}

Result<ScriptSaveOutcome> GameObject::save_slot(std::uint32_t a_slot, std::span<const std::byte> a_data) const
{
    if (!has_save_api(m_api) || !m_api.save_slot)
    {
        return Result<ScriptSaveOutcome>::failure({ErrorCategory::InvalidState, "Script.saves.unavailable"});
    }
    std::uint32_t durable = 0;
    auto result = script_result(m_api.save_slot(m_api.context, a_slot, a_data.data(), a_data.size(), &durable));
    return result.has_value() ? Result<ScriptSaveOutcome>::success({durable != 0})
                              : Result<ScriptSaveOutcome>::failure(*result.try_error());
}

Result<bool> GameObject::remove_slot(std::uint32_t a_slot) const
{
    if (!has_save_api(m_api) || !m_api.remove_slot)
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "Script.saves.unavailable"});
    }
    std::uint32_t removed = 0;
    auto result = script_result(m_api.remove_slot(m_api.context, a_slot, &removed));
    return result.has_value() ? Result<bool>::success(removed != 0) : Result<bool>::failure(*result.try_error());
}

Result<void> GameObject::draw_ui(const CueScriptUiShape &a_shape) const
{
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_29 ||
        m_api.structSize < offsetof(CueScriptEngineApi, draw_polygon) || !m_api.draw_ui)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.draw_ui.unavailable"});
    }
    return script_result(m_api.draw_ui(m_api.context, &a_shape));
}

Result<void> GameObject::draw_polygon(std::span<const math::float2> a_points, UIColor a_color, float a_thickness,
                                      std::uint32_t a_layer) const
{
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_30 || m_api.structSize < offsetof(CueScriptEngineApi, set_material_parameter) ||
        !m_api.draw_polygon)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.draw_polygon.unavailable"});
    }
    // ABI の配列は Math 型のアラインメントに依存させない
    std::array<CueScriptUiPoint, CUE_SCRIPT_UI_MAX_POLYGON_POINTS> points;
    if (a_points.size() < 3 || a_points.size() > points.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.draw_polygon.count"});
    }
    for (std::size_t i = 0; i < a_points.size(); ++i)
    {
        points[i] = {a_points[i].x, a_points[i].y};
    }
    return script_result(m_api.draw_polygon(m_api.context, points.data(), static_cast<std::uint32_t>(a_points.size()),
                                            a_color.abi(), a_thickness, a_layer));
}

Result<void> GameObject::draw_image(GameUiRect a_rect, const TextureRef &a_texture, UIColor a_color, float a_degrees,
                                    math::float2 a_pivot, std::array<float, 4> a_slices, std::uint32_t a_layer) const
{
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_30 || m_api.structSize < offsetof(CueScriptEngineApi, set_material_parameter) ||
        !m_api.draw_image)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.draw_image.unavailable"});
    }
    if (a_texture.id.empty())
    {
        return Result<void>::success();
    }
    if (a_texture.id.size() != 36)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.draw_image.id"});
    }
    const CueScriptUiImage image{
        borrow(a_texture.id),   {a_rect.x, a_rect.y, a_rect.width, a_rect.height},    a_color.abi(), a_degrees,
        {a_pivot.x, a_pivot.y}, {a_slices[0], a_slices[1], a_slices[2], a_slices[3]}, a_layer};
    return script_result(m_api.draw_image(m_api.context, &image));
}

Result<bool> GameObject::submit_game_ui(std::uint32_t a_kind, GameUiRect a_rect, std::string_view a_text,
                                        float a_fraction, const UIStyle *a_style) const
{
    if (m_api.structSize < offsetof(CueScriptEngineApi, play_sound) || !m_api.game_ui)
    {
        return Result<bool>::failure({ErrorCategory::InvalidState, "Script.game_ui.unavailable"});
    }
    if (a_text.size() > (std::numeric_limits<std::uint32_t>::max)())
    {
        return Result<bool>::failure({ErrorCategory::InvalidArgument, "Script.game_ui.text_size"});
    }
    const CueScriptUiWidget widget{a_kind, a_rect.x, a_rect.y, a_rect.width, a_rect.height, a_fraction,
                                   borrow(a_text)};
    std::uint32_t activated = 0;
    if (a_style)
    {
        if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_29 ||
            m_api.structSize < offsetof(CueScriptEngineApi, draw_polygon) || !m_api.styled_ui)
        {
            return Result<bool>::failure({ErrorCategory::InvalidState, "Script.styled_ui.unavailable"});
        }
        const CueScriptUiStyle style{a_style->background.abi(), a_style->text.abi(),  a_style->border.abi(),
                                     a_style->fill.abi(),       a_style->borderWidth, a_style->radius,
                                     a_style->padding,          a_style->opacity};
        auto result = script_result(m_api.styled_ui(m_api.context, &widget, &style, &activated));
        return result.has_value() ? Result<bool>::success(activated != 0) : Result<bool>::failure(*result.try_error());
    }
    auto submitted = script_result(m_api.game_ui(m_api.context, &widget, &activated));
    return submitted.has_value() ? Result<bool>::success(activated != 0)
                                 : Result<bool>::failure(*submitted.try_error());
}

Result<void> GameObject::play_sound(std::string_view a_clipId, float a_gain) const
{
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_16 ||
        m_api.structSize < offsetof(CueScriptEngineApi, set_audio_volume) || !m_api.play_sound)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.play_sound.unavailable"});
    }
    if (a_clipId.size() > k_maxScriptPropertyTextBytes)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.play_sound.clip_id"});
    }
    constexpr auto k_end = offsetof(CueScriptEngineApi, play_entity_sound) + sizeof(CueScriptEngineApi::play_entity_sound);
    if (m_api.abiVersion > CUE_SCRIPT_ABI_VERSION_37 && m_api.structSize >= k_end && m_api.play_entity_sound)
    {
        return script_result(m_api.play_entity_sound(m_api.context, m_entity, borrow(a_clipId), a_gain));
    }
    return script_result(m_api.play_sound(m_api.context, borrow(a_clipId), a_gain));
}

Result<void> GameObject::control_audio_source(std::uint32_t a_operation, float a_gain) const
{
    constexpr auto k_end = offsetof(CueScriptEngineApi, control_audio_source) +
                          sizeof(CueScriptEngineApi::control_audio_source);
    if (m_api.structSize < k_end || !m_api.control_audio_source)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.audio_source.unavailable"});
    }
    return script_result(m_api.control_audio_source(m_api.context, m_entity, a_operation, a_gain));
}

Result<void> GameObject::set_audio_volume(ScriptAudioBus a_bus, float a_volume) const
{
    constexpr auto k_fieldEnd =
        offsetof(CueScriptEngineApi, set_audio_volume) + sizeof(CueScriptEngineApi::set_audio_volume);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_16 || m_api.structSize < k_fieldEnd || !m_api.set_audio_volume)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.audio_volume.unavailable"});
    }
    return script_result(m_api.set_audio_volume(m_api.context, static_cast<std::uint32_t>(a_bus), a_volume));
}

Result<std::optional<ScriptRayHit>> GameObject::raycast(math::float3 a_origin, math::float3 a_direction,
                                                       float a_distance, bool a_includeTriggers) const
{
    using rayResult = Result<std::optional<ScriptRayHit>>;
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, raycast) + sizeof(CueScriptEngineApi::raycast);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_17 || m_api.structSize < k_fieldEnd || !m_api.raycast)
    {
        return rayResult::failure({ErrorCategory::InvalidState, "Script.raycast.unavailable"});
    }
    const float origin[]{a_origin.x, a_origin.y, a_origin.z};
    const float direction[]{a_direction.x, a_direction.y, a_direction.z};
    CueScriptRayHit hit{};
    auto cast = script_result(m_api.raycast(m_api.context, m_entity, origin, direction, a_distance,
                                            a_includeTriggers ? 1u : 0u, &hit));
    return cast_result(std::move(cast), hit);
}

Result<std::optional<ScriptRayHit>> GameObject::raycast_filtered(math::float3 a_origin, math::float3 a_direction,
    float a_distance, ScriptPhysicsFilter a_filter) const
{
    return query_cast(m_api, m_entity, {{a_origin.x, a_origin.y, a_origin.z},
        {a_direction.x, a_direction.y, a_direction.z}, a_distance, 0.0f, 0.0f, 0u,
        a_filter.includesTriggers ? 1u : 0u, a_filter.layers});
}

Result<std::optional<ScriptRayHit>> GameObject::sphere_cast(math::float3 a_origin, float a_radius,
    math::float3 a_direction, float a_distance, ScriptPhysicsFilter a_filter) const
{
    return query_cast(m_api, m_entity, {{a_origin.x, a_origin.y, a_origin.z},
        {a_direction.x, a_direction.y, a_direction.z}, a_distance, a_radius, 0.0f, 1u,
        a_filter.includesTriggers ? 1u : 0u, a_filter.layers});
}

Result<std::optional<ScriptRayHit>> GameObject::capsule_cast(math::float3 a_origin, float a_radius, float a_halfHeight,
    math::float3 a_direction, float a_distance, ScriptPhysicsFilter a_filter) const
{
    return query_cast(m_api, m_entity, {{a_origin.x, a_origin.y, a_origin.z},
        {a_direction.x, a_direction.y, a_direction.z}, a_distance, a_radius, a_halfHeight, 2u,
        a_filter.includesTriggers ? 1u : 0u, a_filter.layers});
}

Result<std::vector<CueScriptEntity>> GameObject::overlap_box(math::float3 a_center, math::float3 a_halfExtents,
                                                             ScriptPhysicsFilter a_filter) const
{
    using overlapResult = Result<std::vector<CueScriptEntity>>;
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, overlap_box) + sizeof(CueScriptEngineApi::overlap_box);
    if (m_api.structSize < k_fieldEnd || !m_api.overlap_box)
    {
        return overlapResult::failure({ErrorCategory::InvalidState, "Script.overlap_box.unavailable"});
    }
    const float center[]{a_center.x, a_center.y, a_center.z};
    const float extent[]{a_halfExtents.x, a_halfExtents.y, a_halfExtents.z};
    std::vector<CueScriptEntity> entities;
    auto queried = script_result(m_api.overlap_box(m_api.context, m_entity, center, extent,
        a_filter.layers, a_filter.includesTriggers ? 1u : 0u, &entities, collect_overlap));
    if (!queried.has_value())
    {
        return overlapResult::failure(*queried.try_error());
    }
    return overlapResult::success(std::move(entities));
}

Result<void> GameObject::add_force(math::float3 a_force) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, add_force) + sizeof(CueScriptEngineApi::add_force);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_17 || m_api.structSize < k_fieldEnd || !m_api.add_force)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.add_force.unavailable"});
    }
    const float force[]{a_force.x, a_force.y, a_force.z};
    return script_result(m_api.add_force(m_api.context, m_entity, force));
}

Result<void> GameObject::add_impulse(math::float3 a_impulse) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, add_impulse) + sizeof(CueScriptEngineApi::add_impulse);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_17 || m_api.structSize < k_fieldEnd || !m_api.add_impulse)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.add_impulse.unavailable"});
    }
    const float impulse[]{a_impulse.x, a_impulse.y, a_impulse.z};
    return script_result(m_api.add_impulse(m_api.context, m_entity, impulse));
}

Result<void> GameObject::play_animation(std::uint16_t a_clip, ScriptAnimationOptions a_options) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, play_animation) + sizeof(CueScriptEngineApi::play_animation);
    if (m_api.structSize < k_fieldEnd || !m_api.play_animation)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.play_animation.unavailable"});
    }
    return script_result(m_api.play_animation(m_api.context, m_entity, a_clip, a_options.startSeconds, a_options.speed,
                                              a_options.transitionSeconds, a_options.isLooping ? 1u : 0u));
}

Result<void> GameObject::set_animation_speed(float a_speed) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, set_animation_speed) +
                               sizeof(CueScriptEngineApi::set_animation_speed);
    if (m_api.structSize < k_fieldEnd || !m_api.set_animation_speed)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.set_animation_speed.unavailable"});
    }
    return script_result(m_api.set_animation_speed(m_api.context, m_entity, a_speed));
}

Result<void> GameObject::set_animation_parameter(std::string_view a_name, CueScriptAnimationParameterKind a_kind,
                                                 double a_value) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, set_animation_parameter) +
                                sizeof(CueScriptEngineApi::set_animation_parameter);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_26 || m_api.structSize < k_fieldEnd ||
        !m_api.set_animation_parameter)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.set_animation_parameter.unavailable"});
    }
    if (a_name.empty() || a_name.size() > (std::numeric_limits<std::uint32_t>::max)())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.set_animation_parameter.name"});
    }
    return script_result(m_api.set_animation_parameter(m_api.context, m_entity, borrow(a_name),
                                                        static_cast<std::uint32_t>(a_kind), a_value));
}

Result<void> GameObject::set_animation_playing(bool a_playing) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, set_animation_playing) +
                               sizeof(CueScriptEngineApi::set_animation_playing);
    if (m_api.structSize < k_fieldEnd || !m_api.set_animation_playing)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.set_animation_playing.unavailable"});
    }
    return script_result(m_api.set_animation_playing(m_api.context, m_entity, a_playing ? 1u : 0u));
}

Result<void> GameObject::seek_animation(float a_seconds) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, seek_animation) + sizeof(CueScriptEngineApi::seek_animation);
    if (m_api.structSize < k_fieldEnd || !m_api.seek_animation)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.seek_animation.unavailable"});
    }
    return script_result(m_api.seek_animation(m_api.context, m_entity, a_seconds));
}

Result<void> GameObject::control_effect(std::uint32_t a_action, double a_value, std::string_view a_name) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, control_effect) + sizeof(CueScriptEngineApi::control_effect);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_21 || m_api.structSize < k_fieldEnd || !m_api.control_effect)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.effect.unavailable"});
    }
    if (a_name.size() > (std::numeric_limits<std::uint32_t>::max)())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.effect.name_size"});
    }
    return script_result(m_api.control_effect(m_api.context, m_entity, a_action, a_value, borrow(a_name)));
}

Result<DisplaySettings> GameObject::display_settings() const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, get_display_settings) +
                                sizeof(CueScriptEngineApi::get_display_settings);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_19 || m_api.structSize < k_fieldEnd || !m_api.get_display_settings)
    {
        return Result<DisplaySettings>::failure({ErrorCategory::InvalidState, "Script.display.unavailable"});
    }
    CueScriptDisplaySettings value{};
    auto result = script_result(m_api.get_display_settings(m_api.context, &value));
    if (!result.has_value())
    {
        return Result<DisplaySettings>::failure(*result.try_error());
    }
    return Result<DisplaySettings>::success({value.width, value.height, value.maxFps, static_cast<DisplayMode>(value.mode),
                                             value.monitor, value.refreshHz, value.aspectWidth, value.aspectHeight,
                                             value.vsync != 0, value.tearing != 0});
}

Result<void> GameObject::set_display_settings(const DisplaySettings &a_display) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, set_display_settings) +
                                sizeof(CueScriptEngineApi::set_display_settings);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_19 || m_api.structSize < k_fieldEnd || !m_api.set_display_settings)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.display.unavailable"});
    }
    const CueScriptDisplaySettings value{a_display.width, a_display.height, a_display.maxFps,
                                         static_cast<std::uint32_t>(a_display.mode), a_display.monitor,
                                         a_display.refreshHz, a_display.aspectWidth, a_display.aspectHeight,
                                         a_display.isVSyncEnabled, a_display.isTearingAllowed};
    return script_result(m_api.set_display_settings(m_api.context, &value));
}

/// @brief 旧 ABI の末尾を参照せず、機能の非対応と問い合わせ自体の失敗を分ける
Result<HardwareFeatureStatus> GameObject::hardware_status(HardwareFeature a_feature) const
{
    using Status = Result<HardwareFeatureStatus>;
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, get_hardware_status) +
                                sizeof(CueScriptEngineApi::get_hardware_status);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_20 || m_api.structSize < k_fieldEnd || !m_api.get_hardware_status)
    {
        return Status::failure({ErrorCategory::InvalidState, "Script.hardware.unavailable"});
    }
    if (a_feature >= HardwareFeature::Count)
    {
        return Status::failure({ErrorCategory::InvalidArgument, "Script.hardware.feature"});
    }
    CueScriptHardwareStatus value{};
    auto result = script_result(m_api.get_hardware_status(m_api.context, static_cast<std::uint32_t>(a_feature), &value));
    if (!result.has_value())
    {
        return Status::failure(*result.try_error());
    }
    if (value.isSupported > 1 || value.isAvailable > 1 || value.isRequested > 1 || value.isEnabled > 1 ||
        value.reason >= static_cast<std::uint32_t>(HardwareReason::Count))
    {
        return Status::failure({ErrorCategory::InvalidState, "Script.hardware.status"});
    }
    return Status::success({value.isSupported != 0, value.isAvailable != 0, value.isRequested != 0,
                            value.isEnabled != 0, static_cast<HardwareReason>(value.reason)});
}

Result<float> GameObject::ui_value() const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, get_ui_value) + sizeof(CueScriptEngineApi::get_ui_value);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_17 || m_api.structSize < k_fieldEnd || !m_api.get_ui_value)
    {
        return Result<float>::failure({ErrorCategory::InvalidState, "Script.ui_value.unavailable"});
    }
    float output = 0.0f;
    auto read = script_result(m_api.get_ui_value(m_api.context, m_entity, &output));
    return read.has_value() ? Result<float>::success(output) : Result<float>::failure(*read.try_error());
}

Result<void> GameObject::set_visual(const CueScriptVisual &a_visual) const
{
    constexpr auto k_end = offsetof(CueScriptEngineApi, set_visual) + sizeof(CueScriptEngineApi::set_visual);
    if (m_api.structSize < k_end || !m_api.set_visual)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.set_visual.unavailable"});
    }
    return script_result(m_api.set_visual(m_api.context, m_entity, &a_visual));
}

Result<void> GameObject::set_point_light(math::float3 a_color, float a_intensity, float a_range) const
{
    return set_visual({CUE_VISUAL_POINT, {a_color.x, a_color.y, a_color.z}, {}, {}, a_intensity, a_range});
}

Result<void> GameObject::set_directional_light(math::float3 a_color, float a_intensity) const
{
    return set_visual({CUE_VISUAL_DIRECTIONAL, {a_color.x, a_color.y, a_color.z}, {}, {}, a_intensity});
}

Result<void> GameObject::set_spot_light(math::float3 a_color, float a_intensity, float a_range,
                                        float a_inner, float a_outer) const
{
    return set_visual({CUE_VISUAL_SPOT, {a_color.x, a_color.y, a_color.z}, {}, {}, a_intensity, a_range,
                       a_inner, a_outer});
}

Result<void> GameObject::set_line(math::float3 a_start, math::float3 a_end, math::float3 a_color, float a_alpha) const
{
    return set_visual({CUE_VISUAL_LINE, {a_color.x, a_color.y, a_color.z, a_alpha}, {a_start.x, a_start.y, a_start.z},
                       {a_end.x, a_end.y, a_end.z}});
}

Result<int> GameObject::visual_asset(int a_slot, CueScriptReplacement a_operation, std::string_view a_id) const
{
    constexpr auto k_end = offsetof(CueScriptEngineApi, visual_asset) + sizeof(CueScriptEngineApi::visual_asset);
    if (m_api.structSize < k_end || !m_api.visual_asset)
    {
        return Result<int>::failure({ErrorCategory::InvalidState, "Script.visual_asset.unavailable"});
    }
    if (a_slot < -1 || a_id.size() > (std::numeric_limits<std::uint32_t>::max)())
    {
        return Result<int>::failure({ErrorCategory::InvalidArgument, "Script.visual_asset.arguments"});
    }
    std::uint32_t value = 0;
    auto call = script_result(m_api.visual_asset(m_api.context, m_entity, a_slot, a_operation, borrow(a_id), &value));
    return call.has_value() ? Result<int>::success(static_cast<int>(value)) : Result<int>::failure(*call.try_error());
}

Result<int> GameObject::replace_model(const ModelRef &a_model) const
{
    return visual_asset(-1, CUE_VISUAL_REPLACE, a_model.id);
}

Result<int> GameObject::model_status() const
{
    return visual_asset(-1, CUE_VISUAL_STATUS);
}

Result<int> GameObject::cancel_model_change() const
{
    return visual_asset(-1, CUE_VISUAL_CANCEL);
}

Result<int> GameObject::set_material_slot(int a_slot, const MaterialRef &a_material) const
{
    return visual_asset(a_slot < 0 ? -2 : a_slot, CUE_VISUAL_REPLACE, a_material.id);
}

Result<int> GameObject::clear_material_slot(int a_slot) const
{
    return visual_asset(a_slot < 0 ? -2 : a_slot, CUE_VISUAL_CLEAR);
}

Result<int> GameObject::material_slot_status(int a_slot) const
{
    return visual_asset(a_slot < 0 ? -2 : a_slot, CUE_VISUAL_STATUS);
}

Result<int> GameObject::cancel_material_slot_change(int a_slot) const
{
    return visual_asset(a_slot < 0 ? -2 : a_slot, CUE_VISUAL_CANCEL);
}

Result<std::uint32_t> GameObject::navigation(std::uint32_t a_operation, float a_x, float a_y, float a_z) const
{
    constexpr auto k_end = offsetof(CueScriptEngineApi, navigation) + sizeof(CueScriptEngineApi::navigation);
    if (m_api.structSize < k_end || !m_api.navigation)
    {
        return Result<std::uint32_t>::failure({ErrorCategory::InvalidState, "Script.navigation.unavailable"});
    }
    const float target[]{a_x, a_y, a_z};
    std::uint32_t status = 0;
    auto called = script_result(m_api.navigation(m_api.context, m_entity, a_operation, target, &status));
    return called.has_value() ? Result<std::uint32_t>::success(status)
                              : Result<std::uint32_t>::failure(*called.try_error());
}

Result<void> GameObject::set_ui_value(float a_value) const
{
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, set_ui_value) + sizeof(CueScriptEngineApi::set_ui_value);
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_17 || m_api.structSize < k_fieldEnd || !m_api.set_ui_value)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.set_ui_value.unavailable"});
    }
    return script_result(m_api.set_ui_value(m_api.context, m_entity, a_value));
}

Result<std::optional<detail::ScriptTableRecord>> detail::ScriptTableAccess::read(
    const GameObject &a_object, std::string_view a_assetId, ScriptAssetKind a_kind, std::string_view a_rowId)
{
    using TableResult = Result<std::optional<ScriptTableRecord>>;
    auto &api = a_object.m_api;
    if (a_assetId.empty() || a_assetId.size() > k_maxScriptPropertyTextBytes ||
        a_rowId.size() > (std::numeric_limits<std::uint32_t>::max)() || !is_script_table_kind(a_kind))
    {
        return TableResult::failure({ErrorCategory::InvalidArgument, "Script.table_id"});
    }

    CueScriptTableRowV2 row{};
    CueScriptStatus status{};
    const auto kind = static_cast<std::uint32_t>(a_kind);
    constexpr auto k_rowV2 = offsetof(CueScriptEngineApi, read_table_row_v2);
    constexpr auto k_rowV2End = k_rowV2 + sizeof(CueScriptEngineApi::read_table_row_v2);
    if (api.abiVersion > CUE_SCRIPT_ABI_VERSION_15 && api.structSize >= k_rowV2End && api.read_table_row_v2)
    {
        status = api.read_table_row_v2(api.context, borrow(a_assetId), kind, borrow(a_rowId), &row);
    }
    else if (a_kind != ScriptAssetKind::EnemiesTable && api.abiVersion > CUE_SCRIPT_ABI_VERSION_13 &&
             api.structSize >= k_rowV2 && api.read_table_row)
    {
        CueScriptTableRow legacy{};
        status = api.read_table_row(api.context, borrow(a_assetId), kind, borrow(a_rowId), &legacy);
        row = {legacy.text, {}, legacy.attack, legacy.price, 0, 0, legacy.found};
    }
    else
    {
        return TableResult::failure({ErrorCategory::InvalidState, "Script.table_api"});
    }
    auto result = script_result(status);
    if (auto *error = result.try_error())
    {
        return TableResult::failure(std::move(*error));
    }
    if (row.found == 0)
    {
        return TableResult::success(std::nullopt);
    }
    if (row.found != 1 || a_rowId.empty() || !row.text.data || row.text.size == 0 ||
        (row.en.size != 0 && !row.en.data))
    {
        return TableResult::failure({ErrorCategory::InvalidArgument, "Script.table_row_value"});
    }
    std::optional<std::string> english;
    if (row.en.size != 0)
    {
        english.emplace(row.en.data, row.en.size);
    }
    return TableResult::success(ScriptTableRecord{std::string(row.text.data, row.text.size), std::move(english),
                                                  row.attack, row.price, row.hp, row.attackIntervalMs});
}

Result<void> script_result(CueScriptStatus a_status)
{
    if (a_status.code == 0)
        return Result<void>::success();
    const auto end = std::find(std::begin(a_status.message), std::end(a_status.message), '\0');
    const auto category = a_status.code == 1   ? ErrorCategory::InvalidArgument
                          : a_status.code == 2 ? ErrorCategory::PlatformFailure
                                               : ErrorCategory::Fatal;
    return Result<void>::failure({category, std::string(a_status.message, end)});
}

CueScriptStatus script_status(const Error &a_error) noexcept
{
    CueScriptStatus result{};
    result.code = a_error.category == ErrorCategory::Fatal             ? 3
                  : a_error.category == ErrorCategory::PlatformFailure ? 2
                                                                       : 1;
    const auto size = (std::min)(a_error.operation.size(), sizeof(result.message) - 1);
    std::memcpy(result.message, a_error.operation.data(), size);
    return result;
}

CueScriptStatus script_exception_status() noexcept
{
    CueScriptStatus status{};
    status.code = 3;
    constexpr char message[] = "Script.unhandled_exception";
    std::memcpy(status.message, message, sizeof(message));
    return status;
}

GameObject::GameObject(const CueScriptEngineApi &a_api, CueScriptEntity a_entity) noexcept
    : GameObject(a_api, a_entity, nullptr)
{
}

GameObject::GameObject(const CueScriptEngineApi &a_api, CueScriptEntity a_entity, ScriptAccess *a_access) noexcept
    : m_api(a_api), m_entity(a_entity), m_access(a_access)
{
}

thread_local GameObject::CallbackScope *GameObject::CallbackScope::s_current = nullptr;

const GameObject *GameObject::current() noexcept
{
    const auto *callback = CallbackScope::current();
    return callback ? &callback->object : nullptr;
}

GameObject::CallbackScope::CallbackScope(Behaviour &a_script, const GameObject &a_object,
                                         UpdateContext a_update) noexcept
    : object(a_object), update(a_update), m_script(a_script), m_previousScript(a_script.m_callback),
      m_previousModule(a_object.m_access->callback), m_previousOnThread(s_current)
{
    m_script.m_entity = a_object.m_entity;
    m_script.m_scriptAccess = a_object.m_access;
    m_script.m_callback = this;
    a_object.m_access->callback = this;
    s_current = this;
}

GameObject::CallbackScope::~CallbackScope()
{
    m_script.m_callback = m_previousScript;
    object.m_access->callback = m_previousModule;
    s_current = m_previousOnThread;
}

CueScriptInstance GameObject::CallbackScope::instance_token() const noexcept
{
    return m_script.m_instanceToken;
}

void GameObject::CallbackScope::remember(Result<void> a_result)
{
    if (!a_result.has_value() && !m_error)
    {
        m_error.emplace(std::move(*a_result.try_error()));
    }
}

CueScriptEntity GameObject::handle() const noexcept
{
    return m_entity;
}

Result<bool> GameObject::is_alive() const
{
    if (!m_api.is_alive)
        return Result<bool>::failure({ErrorCategory::InvalidState, "GameObject.is_alive.api"});
    std::uint32_t alive = 0;
    auto result = script_result(m_api.is_alive(m_api.context, m_entity, &alive));
    if (!result.has_value())
        return Result<bool>::failure(*result.try_error());
    if (alive > 1)
        return Result<bool>::failure({ErrorCategory::InvalidArgument, "GameObject.is_alive.value"});
    return Result<bool>::success(alive != 0);
}

Result<math::floatTransform> GameObject::transform() const
{
    if (!m_api.get_transform)
        return Result<math::floatTransform>::failure({ErrorCategory::InvalidState, "GameObject.transform.api"});
    CueScriptTransform value{};
    auto result = script_result(m_api.get_transform(m_api.context, m_entity, &value));
    if (!result.has_value())
        return Result<math::floatTransform>::failure(*result.try_error());
    math::floatTransform transform{{value.position[0], value.position[1], value.position[2]},
                                   {value.rotation[0], value.rotation[1], value.rotation[2], value.rotation[3]},
                                   {value.scale[0], value.scale[1], value.scale[2]}};
    auto matrix = transform.to_matrix();
    if (!matrix.has_value())
        return Result<math::floatTransform>::failure(*matrix.try_error());
    return Result<math::floatTransform>::success(transform);
}

Result<void> GameObject::set_transform(const math::floatTransform &a_transform) const
{
    if (!m_api.set_transform)
        return Result<void>::failure({ErrorCategory::InvalidState, "GameObject.set_transform.api"});
    auto matrix = a_transform.to_matrix();
    if (!matrix.has_value())
        return Result<void>::failure(*matrix.try_error());
    const CueScriptTransform value{
        {a_transform.position.x, a_transform.position.y, a_transform.position.z},
        {a_transform.rotation.x, a_transform.rotation.y, a_transform.rotation.z, a_transform.rotation.w},
        {a_transform.scale.x, a_transform.scale.y, a_transform.scale.z}};
    return script_result(m_api.set_transform(m_api.context, m_entity, &value));
}

Result<void> GameObject::change_transform(const CueScriptTransformChange &a_change) const
{
    if (!m_api.change_transform)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GameObject.change_transform.api"});
    }
    return script_result(m_api.change_transform(m_api.context, m_entity, &a_change));
}

Result<ScriptCamera> GameObject::camera() const
{
    if (!m_api.get_camera)
    {
        return Result<ScriptCamera>::failure({ErrorCategory::InvalidState, "GameObject.camera.api"});
    }
    CueScriptCamera value{};
    auto result = script_result(m_api.get_camera(m_api.context, m_entity, &value));
    if (!result.has_value())
    {
        return Result<ScriptCamera>::failure(*result.try_error());
    }
    return Result<ScriptCamera>::success({value.verticalFovRadians, value.nearClip, value.farClip});
}

Result<ScriptMeshRenderer> GameObject::mesh_renderer() const
{
    if (!m_api.get_mesh_renderer)
    {
        return Result<ScriptMeshRenderer>::failure({ErrorCategory::InvalidState, "GameObject.mesh_renderer.api"});
    }
    CueScriptMeshRenderer value{};
    auto result = script_result(m_api.get_mesh_renderer(m_api.context, m_entity, &value));
    if (!result.has_value())
    {
        return Result<ScriptMeshRenderer>::failure(*result.try_error());
    }
    if (!value.assetIdSize || value.assetIdSize > sizeof(value.assetId))
    {
        return Result<ScriptMeshRenderer>::failure({ErrorCategory::InvalidArgument, "GameObject.mesh_renderer.asset"});
    }
    return Result<ScriptMeshRenderer>::success({std::string(value.assetId, value.assetIdSize)});
}

Result<Behaviour *> GameObject::find_script(const std::type_info &a_type, std::string_view a_instanceId) const
{
    if (!m_access || !m_access->callback || !m_api.find_script || *m_access->callDepth >= k_maxCallDepth)
    {
        return Result<Behaviour *>::failure({ErrorCategory::InvalidState, "GameObject.with_script.context_or_depth"});
    }
    return m_access->find(m_access->context, *this, a_type, a_instanceId);
}

Result<GameObject> GameObject::find_by_name(std::string_view a_name) const
{
    if (!m_api.get_scene_instance)
    {
        return Result<GameObject>::failure({ErrorCategory::InvalidState, "GameObject.find_by_name.scene_api"});
    }
    CueScriptSceneInstance scene{};
    auto result = script_result(m_api.get_scene_instance(m_api.context, m_entity, &scene));
    if (!result.has_value())
    {
        return Result<GameObject>::failure(*result.try_error());
    }
    return find_by_name(scene, a_name);
}

Result<GameObject> GameObject::find_by_name(CueScriptSceneInstance a_instance, std::string_view a_name) const
{
    if (!m_api.find_by_name || a_name.empty() || a_name.size() > (std::numeric_limits<std::uint32_t>::max)())
        return Result<GameObject>::failure({ErrorCategory::InvalidArgument, "GameObject.find_by_name.arguments"});
    CueScriptEntity found{};
    auto result = script_result(m_api.find_by_name(m_api.context, a_instance, borrow(a_name), &found));
    if (!result.has_value())
        return Result<GameObject>::failure(*result.try_error());
    return Result<GameObject>::success(GameObject(m_api, found, m_access));
}

Result<void> GameObject::report(std::uint32_t a_severity, std::string_view a_text) const
{
    if (!m_api.report || a_text.size() > (std::numeric_limits<std::uint32_t>::max)())
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameObject.report.arguments"});
    constexpr auto k_fieldEnd = offsetof(CueScriptEngineApi, report_instance) +
                                sizeof(CueScriptEngineApi::report_instance);
    const auto *callback = CallbackScope::current();
    if (m_api.abiVersion > CUE_SCRIPT_ABI_VERSION_27 && m_api.structSize >= k_fieldEnd && m_api.report_instance &&
        callback && &callback->object.m_api == &m_api)
    {
        const auto token = callback->instance_token();
        return script_result(m_api.report_instance(m_api.context, token, a_severity, borrow(a_text)));
    }
    return script_result(m_api.report(m_api.context, a_severity, borrow(a_text)));
}

/// @brief 旧 ABI の場合は未対応とし、異なる長さのテーブルを参照しない
Result<void> GameObject::set_ui_text(std::string_view a_text) const
{
    if (a_text.size() > (std::numeric_limits<std::uint32_t>::max)())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.set_ui_text.size"});
    }
    constexpr auto k_end = offsetof(CueScriptEngineApi, set_ui_text) + sizeof(CueScriptEngineApi::set_ui_text);
    if (m_api.structSize < k_end || !m_api.set_ui_text)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.set_ui_text.unavailable"});
    }
    return script_result(m_api.set_ui_text(m_api.context, m_entity, borrow(a_text)));
}

/// @brief ファイルの扱いをゲーム側に公開せず、失敗したときは元の入力を保つ
Result<void> GameObject::input_profile(InputProfileOperation a_operation, std::uint32_t a_player) const
{
    constexpr auto k_end = offsetof(CueScriptEngineApi, input_profile) + sizeof(CueScriptEngineApi::input_profile);
    if (m_api.structSize < k_end || !m_api.input_profile)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Script.input_profile.unavailable"});
    }
    return script_result(m_api.input_profile(m_api.context, static_cast<std::uint32_t>(a_operation), a_player));
}

/// @brief 現在の更新に属する入力を旧 ABI との互換性を保ちながら取得する
Result<GameInputFrame> GameObject::input() const
{
    using inputResult = Result<GameInputFrame>;
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_7 ||
        m_api.structSize < offsetof(CueScriptEngineApi, set_main_camera) || !m_api.read_input)
    {
        return inputResult::failure({ErrorCategory::InvalidState, "GameObject.input_api"});
    }
    CueScriptInput data{};
    auto read = script_result(m_api.read_input(m_api.context, &data));
    if (!read.has_value())
    {
        return inputResult::failure(std::move(*read.try_error()));
    }
    GameInputFrame result;
    static_assert(result.keys.size() <= CUE_SCRIPT_INPUT_KEY_CAPACITY);
    static_assert(result.buttons.size() == CUE_SCRIPT_INPUT_BUTTON_CAPACITY);
    std::copy_n(data.keys, result.keys.size(), result.keys.begin());
    std::copy_n(data.buttons, result.buttons.size(), result.buttons.begin());
    result.mouseDeltaX = data.mouseDeltaX;
    result.mouseDeltaY = data.mouseDeltaY;
    result.wheelX = data.wheelX;
    result.wheelY = data.wheelY;
    result.isCaptured = data.isCaptured != 0;
    constexpr auto k_pointerFields = offsetof(CueScriptEngineApi, read_pointer) + sizeof(CueScriptEngineApi::read_pointer);
    if (m_api.structSize >= k_pointerFields && m_api.read_pointer)
    {
        CueScriptPointer pointer{};
        auto received = script_result(m_api.read_pointer(m_api.context, &pointer));
        if (!received.has_value())
        {
            return inputResult::failure(*received.try_error());
        }
        result.hasPointer = pointer.hasPointer != 0;
        result.pointerX = pointer.x;
        result.pointerY = pointer.y;
        result.hasPointerPress = pointer.hasPress != 0;
        result.pointerPressX = pointer.pressX;
        result.pointerPressY = pointer.pressY;
        result.didReset = pointer.didReset != 0;
    }
    constexpr auto k_gamepadFields = offsetof(CueScriptEngineApi, read_gamepads) + sizeof(CueScriptEngineApi::read_gamepads);
    if (m_api.structSize >= k_gamepadFields && m_api.read_gamepads)
    {
        std::array<CueScriptGamepadInput, CUE_SCRIPT_GAMEPAD_CAPACITY> pads{};
        auto received = script_result(m_api.read_gamepads(m_api.context, pads.data(), CUE_SCRIPT_GAMEPAD_CAPACITY));
        if (!received.has_value())
        {
            return inputResult::failure(std::move(*received.try_error()));
        }
        static_assert(result.gamepads.size() == pads.size());
        static_assert(k_gamepadButtonCount == CUE_SCRIPT_GAMEPAD_BUTTON_CAPACITY);
        static_assert(k_gamepadAxisCount == CUE_SCRIPT_GAMEPAD_AXIS_CAPACITY);
        for (std::size_t index = 0; index < pads.size(); ++index)
        {
            const auto &from = pads[index];
            auto &to = result.gamepads[index];
            to.isConnected = from.isConnected != 0;
            std::ranges::copy(from.buttons, to.buttons.begin());
            std::ranges::copy(from.axes, to.axes.begin());
        }
    }
    return inputResult::success(result);
}

Result<InputActionState> GameObject::try_input_action(std::string_view a_name) const
{
    using actionResult = Result<InputActionState>;
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_9 || m_api.structSize < offsetof(CueScriptEngineApi, get_active) ||
        !m_api.read_input_action)
    {
        return actionResult::failure({ErrorCategory::InvalidState, "GameObject.input_action_api"});
    }
    if (a_name.empty() || a_name.size() > 128)
    {
        return actionResult::failure({ErrorCategory::InvalidArgument, "GameObject.input_action_name"});
    }
    CueScriptInputAction data{};
    auto read = script_result(m_api.read_input_action(m_api.context, borrow(a_name), &data));
    if (!read.has_value())
    {
        return actionResult::failure(std::move(*read.try_error()));
    }
    return actionResult::success({{data.x, data.y}, (data.flags & k_inputDown) != 0,
                                  (data.flags & k_inputPressed) != 0, (data.flags & k_inputReleased) != 0});
}

Result<void> GameObject::try_rebind_input(std::string_view a_name, std::size_t a_slot,
                                         inputActionControl a_control) const
{
    if (m_api.abiVersion <= CUE_SCRIPT_ABI_VERSION_9 || m_api.structSize < offsetof(CueScriptEngineApi, get_active) ||
        !m_api.rebind_input_action)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GameObject.input_action_api"});
    }
    if (a_name.empty() || a_name.size() > 128 || a_slot > (std::numeric_limits<std::uint32_t>::max)())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameObject.input_action_binding"});
    }
    static_assert(std::same_as<std::variant_alternative_t<CUE_SCRIPT_INPUT_CONTROL_KEY, inputActionControl>, GameKey>);
    static_assert(std::same_as<std::variant_alternative_t<CUE_SCRIPT_INPUT_CONTROL_MOUSE_BUTTON, inputActionControl>,
                               GameMouseButton>);
    static_assert(std::same_as<std::variant_alternative_t<CUE_SCRIPT_INPUT_CONTROL_MOUSE_AXIS, inputActionControl>,
                               GameMouseAxis>);
    const auto kind = static_cast<std::uint32_t>(a_control.index());
    const auto code = std::visit([](auto a_code) -> std::uint32_t
    {
        if constexpr (std::same_as<decltype(a_code), GamepadBinding>)
        {
            return (static_cast<std::uint32_t>(a_code.slot) << 8) | static_cast<std::uint32_t>(a_code.control);
        }
        else
        {
            return static_cast<std::uint32_t>(a_code);
        }
    }, a_control);
    return script_result(m_api.rebind_input_action(m_api.context, borrow(a_name), static_cast<std::uint32_t>(a_slot),
                                                    kind, code));
}

bool GameObject::has_asset_api() const noexcept
{
    return m_api.abiVersion >= CUE_SCRIPT_ABI_VERSION_4 &&
           m_api.structSize >= offsetof(CueScriptEngineApi, set_base_color_texture) &&
           m_api.request_asset && m_api.asset_status && m_api.cancel_asset && m_api.release_asset;
}

CueScriptEntity GameObject::asset_owner() const noexcept
{
    return m_access && m_access->callback ? m_access->callback->object.m_entity : m_entity;
}

Result<CueScriptAssetRequest> GameObject::request_asset(std::string_view a_id, ScriptAssetKind a_kind) const
{
    return submit_asset(a_id, a_kind, false);
}

Result<CueScriptAssetRequest> GameObject::prefetch_asset(std::string_view a_id, ScriptAssetKind a_kind) const
{
    return submit_asset(a_id, a_kind, true);
}

Result<CueScriptAssetRequest> GameObject::submit_asset(std::string_view a_id, ScriptAssetKind a_kind,
                                                       bool a_isPrefetch) const
{
    using requestResult = Result<CueScriptAssetRequest>;
    if (!has_asset_api())
    {
        return requestResult::failure({ErrorCategory::InvalidState, "GameObject.asset_api"});
    }
    if (a_isPrefetch && (m_api.structSize < offsetof(CueScriptEngineApi, read_input) || !m_api.prefetch_asset))
    {
        return requestResult::failure({ErrorCategory::InvalidState, "GameObject.prefetch_api"});
    }
    if (a_id.empty() || a_id.size() > (std::numeric_limits<std::uint32_t>::max)())
    {
        return requestResult::failure({ErrorCategory::InvalidArgument, "GameObject.asset_id"});
    }
    const auto owner = asset_owner();
    CueScriptAssetRequest request{};
    const auto submit = a_isPrefetch ? m_api.prefetch_asset : m_api.request_asset;
    auto result = script_result(submit(m_api.context, owner, borrow(a_id), static_cast<std::uint32_t>(a_kind), &request));
    if (!result.has_value())
    {
        return requestResult::failure(std::move(*result.try_error()));
    }
    if (request.value == 0 || request.world != owner.world)
    {
        return requestResult::failure({ErrorCategory::InvalidState, "GameObject.asset_request"});
    }
    return requestResult::success(request);
}

Result<ScriptAssetStatus> GameObject::asset_status(CueScriptAssetRequest a_request) const
{
    using statusResult = Result<ScriptAssetStatus>;
    if (!has_asset_api())
        return statusResult::failure({ErrorCategory::InvalidState, "GameObject.asset_api"});
    std::uint32_t value = 0;
    auto result = script_result(m_api.asset_status(m_api.context, asset_owner(), a_request, &value));
    if (!result.has_value())
        return statusResult::failure(std::move(*result.try_error()));
    if (value > CUE_SCRIPT_ASSET_CANCELLED)
        return statusResult::failure({ErrorCategory::InvalidState, "GameObject.asset_status"});
    return statusResult::success(static_cast<ScriptAssetStatus>(value));
}

Result<void> GameObject::cancel_asset(CueScriptAssetRequest a_request) const
{
    if (!has_asset_api())
        return Result<void>::failure({ErrorCategory::InvalidState, "GameObject.asset_api"});
    return script_result(m_api.cancel_asset(m_api.context, asset_owner(), a_request));
}

Result<void> GameObject::release_asset(CueScriptAssetRequest a_request) const
{
    if (!has_asset_api())
        return Result<void>::failure({ErrorCategory::InvalidState, "GameObject.asset_api"});
    return script_result(m_api.release_asset(m_api.context, asset_owner(), a_request));
}

Result<void> GameObject::set_base_color_texture(CueScriptAssetRequest a_request) const
{
    if (a_request.world == 0 || a_request.value == 0)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GameObject.asset_request"});
    if (m_api.abiVersion < CUE_SCRIPT_ABI_VERSION_5 || m_api.structSize < offsetof(CueScriptEngineApi, prefetch_asset) ||
        !m_api.set_base_color_texture)
        return Result<void>::failure({ErrorCategory::InvalidState, "GameObject.texture_api"});
    return script_result(m_api.set_base_color_texture(m_api.context, asset_owner(), m_entity, a_request));
}

Result<void> GameObject::clear_base_color_texture() const
{
    if (m_api.abiVersion < CUE_SCRIPT_ABI_VERSION_5 || m_api.structSize < offsetof(CueScriptEngineApi, prefetch_asset) ||
        !m_api.set_base_color_texture)
        return Result<void>::failure({ErrorCategory::InvalidState, "GameObject.texture_api"});
    return script_result(m_api.set_base_color_texture(m_api.context, asset_owner(), m_entity, {}));
}
} // namespace cue

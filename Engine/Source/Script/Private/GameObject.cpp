#include <Script/GameObject.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>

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
} // namespace

Result<bool> GameObject::submit_game_ui(std::uint32_t a_kind, GameUiRect a_rect, std::string_view a_text,
                                        float a_fraction) const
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
    return script_result(m_api.play_sound(m_api.context, borrow(a_clipId), a_gain));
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
    if (!cast.has_value())
    {
        return rayResult::failure(*cast.try_error());
    }
    if (hit.entity.world == 0)
    {
        return rayResult::success(std::nullopt);
    }
    return rayResult::success(ScriptRayHit{hit.entity, {hit.position[0], hit.position[1], hit.position[2]},
                                          {hit.normal[0], hit.normal[1], hit.normal[2]}, hit.distance});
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
    return script_result(m_api.report(m_api.context, a_severity, borrow(a_text)));
}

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

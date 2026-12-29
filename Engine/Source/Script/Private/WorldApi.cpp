#include <Script/GameObject.h>

#include <cstddef>
#include <utility>

namespace cue
{
namespace
{
/// @brief 新しい Table の有無を確認してから Command を実行する
template <auto Slot, typename... Args>
Result<void> command(const CueScriptEngineApi &a_api, bool a_available, Args... a_args)
{
    if (!a_available || !(a_api.*Slot))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GameObject.world_api"});
    }
    return script_result((a_api.*Slot)(a_api.context, a_args...));
}

/// @brief ABI の出力 Buffer を値で返し、失敗時の未確定値を公開しない
template <typename T, auto Slot, typename... Args>
Result<T> query(const CueScriptEngineApi &a_api, bool a_available, Args... a_args)
{
    T value{};
    auto result = command<Slot>(a_api, a_available, a_args..., &value);
    if (!result.has_value())
    {
        return Result<T>::failure(std::move(*result.try_error()));
    }
    return Result<T>::success(value);
}

/// @brief World に渡す ID が空または上限外なら ABI 呼出を省く
CueScriptString object_id(std::string_view a_id) noexcept
{
    return {a_id.size() <= 1024 ? a_id.data() : nullptr, a_id.size() <= 1024 ? static_cast<std::uint32_t>(a_id.size()) : 0u};
}

/// @brief 旧 Module の API 末尾は参照せず、成分を ABI の連続値にして呼び出す
Result<void> set_parameter(const CueScriptEngineApi &a_api, CueScriptEntity a_entity, int a_slot,
                           std::string_view a_name, std::span<const float> a_values)
{
    return command<&CueScriptEngineApi::set_material_parameter>(
        a_api,
        a_api.abiVersion > CUE_SCRIPT_ABI_VERSION_31 &&
            a_api.structSize >=
                offsetof(CueScriptEngineApi, set_material_parameter) + sizeof(a_api.set_material_parameter),
        a_entity, a_slot, object_id(a_name), a_values.data(), static_cast<std::uint32_t>(a_values.size()));
}
} // namespace

bool GameObject::has_world_api() const noexcept
{
    return m_api.abiVersion >= CUE_SCRIPT_ABI_VERSION_9 &&
           m_api.structSize >= offsetof(CueScriptEngineApi, read_input_action);
}

Result<CueScriptSceneInstance> GameObject::scene_instance() const
{
    return query<CueScriptSceneInstance, &CueScriptEngineApi::get_scene_instance>(m_api, true, m_entity);
}

Result<GameObject> GameObject::find_by_id(std::string_view a_id) const
{
    auto instance = scene_instance();
    if (!instance.has_value())
    {
        return Result<GameObject>::failure(std::move(*instance.try_error()));
    }
    return find_by_id(*instance.try_value(), a_id);
}

Result<GameObject> GameObject::find_by_id(CueScriptSceneInstance a_instance, std::string_view a_id) const
{
    auto result = query<CueScriptEntity, &CueScriptEngineApi::find_by_id>(m_api, has_world_api(), a_instance, object_id(a_id));
    if (!result.has_value())
    {
        return Result<GameObject>::failure(std::move(*result.try_error()));
    }
    return Result<GameObject>::success(GameObject(m_api, *result.try_value(), m_access));
}

Result<GameObject> GameObject::resolve(CueScriptEntity a_entity) const
{
    auto object = GameObject(m_api, a_entity, m_access);
    auto alive = object.is_alive();
    if (!alive.has_value())
    {
        return Result<GameObject>::failure(std::move(*alive.try_error()));
    }
    if (!*alive.try_value())
    {
        return Result<GameObject>::failure({ErrorCategory::InvalidArgument, "GameObject.resolve.stale"});
    }
    return Result<GameObject>::success(object);
}

Result<void> GameObject::set_main_camera() const
{
    return command<&CueScriptEngineApi::set_main_camera>(m_api, has_world_api(), m_entity);
}

Result<void> GameObject::clear_main_camera() const
{
    return command<&CueScriptEngineApi::set_main_camera>(m_api, has_world_api(), CueScriptEntity{});
}

Result<CueScriptEntity> GameObject::main_camera() const
{
    return query<CueScriptEntity, &CueScriptEngineApi::get_main_camera>(m_api, has_world_api());
}

Result<void> GameObject::set_camera(const ScriptCamera &a_camera) const
{
    const CueScriptCamera value{a_camera.verticalFovRadians, a_camera.nearClip, a_camera.farClip};
    return command<&CueScriptEngineApi::set_camera>(m_api, has_world_api(), m_entity, &value);
}

Result<void> GameObject::set_active(bool a_active) const
{
    return command<&CueScriptEngineApi::set_active>(m_api, has_world_api(), m_entity, a_active ? 1u : 0u);
}

Result<bool> GameObject::is_active() const
{
    const bool hasActive = m_api.abiVersion > CUE_SCRIPT_ABI_VERSION_11 &&
                           m_api.structSize >= offsetof(CueScriptEngineApi, read_table_row);
    auto result = query<std::uint32_t, &CueScriptEngineApi::get_active>(m_api, hasActive, m_entity);
    if (const auto *error = result.try_error())
    {
        return Result<bool>::failure(*error);
    }
    const auto active = result.take_value();
    if (active > 1u)
    {
        return Result<bool>::failure({ErrorCategory::InvalidArgument, "GameObject.is_active.value"});
    }
    return Result<bool>::success(active != 0u);
}

Result<void> GameObject::create_object(std::string_view a_id, std::string_view a_name) const
{
    constexpr auto k_end = offsetof(CueScriptEngineApi, create_object) + sizeof(CueScriptEngineApi::create_object);
    return command<&CueScriptEngineApi::create_object>(m_api, m_api.abiVersion > CUE_SCRIPT_ABI_VERSION_28 &&
                                                                 m_api.structSize >= k_end,
                                                       m_entity, object_id(a_id), object_id(a_name));
}

Result<void> GameObject::change_component_by_kind(std::uint32_t a_kind, bool a_add) const
{
    constexpr auto k_end = offsetof(CueScriptEngineApi, change_component) + sizeof(CueScriptEngineApi::change_component);
    return command<&CueScriptEngineApi::change_component>(
        m_api, m_api.abiVersion > CUE_SCRIPT_ABI_VERSION_28 && m_api.structSize >= k_end, m_entity, a_kind,
        a_add ? 1u : 0u);
}

Result<void> GameObject::destroy() const
{
    return command<&CueScriptEngineApi::destroy_entity>(m_api, has_world_api(), m_entity);
}

Result<void> GameObject::set_parent(CueScriptEntity a_parent) const
{
    return command<&CueScriptEngineApi::set_parent>(m_api, has_world_api(), m_entity, a_parent);
}

Result<CueScriptEntity> GameObject::parent() const
{
    return query<CueScriptEntity, &CueScriptEngineApi::get_parent>(m_api, has_world_api(), m_entity);
}

Result<math::floatTransform> GameObject::world_transform() const
{
    auto result = query<CueScriptTransform, &CueScriptEngineApi::get_world_transform>(m_api, has_world_api(), m_entity);
    if (!result.has_value())
    {
        return Result<math::floatTransform>::failure(std::move(*result.try_error()));
    }
    const auto &value = *result.try_value();
    return Result<math::floatTransform>::success({{value.position[0], value.position[1], value.position[2]},
        {value.rotation[0], value.rotation[1], value.rotation[2], value.rotation[3]},
        {value.scale[0], value.scale[1], value.scale[2]}});
}

Result<void> GameObject::set_material_float(int a_slot, std::string_view a_name, float a_value) const
{
    const std::array values{a_value};
    return set_parameter(m_api, m_entity, a_slot, a_name, values);
}

Result<void> GameObject::set_material_vector(int a_slot, std::string_view a_name, math::float2 a_value) const
{
    const std::array values{a_value.x, a_value.y};
    return set_parameter(m_api, m_entity, a_slot, a_name, values);
}

Result<void> GameObject::set_material_vector(int a_slot, std::string_view a_name, math::float3 a_value) const
{
    const std::array values{a_value.x, a_value.y, a_value.z};
    return set_parameter(m_api, m_entity, a_slot, a_name, values);
}

Result<void> GameObject::set_material_vector(int a_slot, std::string_view a_name, math::float4 a_value) const
{
    const std::array values{a_value.x, a_value.y, a_value.z, a_value.w};
    return set_parameter(m_api, m_entity, a_slot, a_name, values);
}

Result<void> GameObject::set_material_color(int a_slot, std::string_view a_name, math::float4 a_value) const
{
    return set_material_vector(a_slot, a_name, a_value);
}

Result<void> GameObject::clear_material_parameter(int a_slot, std::string_view a_name) const
{
    return set_parameter(m_api, m_entity, a_slot, a_name, {});
}

Result<void> GameObject::set_base_color(std::optional<std::array<float, 4>> a_color) const
{
    return command<&CueScriptEngineApi::set_base_color>(m_api, has_world_api(), m_entity,
                                                        a_color ? a_color->data() : nullptr);
}

Result<void> GameObject::set_material(CueScriptAssetRequest a_request) const
{
    return command<&CueScriptEngineApi::set_material>(m_api, has_world_api(), asset_owner(), m_entity, a_request);
}

Result<CueScriptSceneRequest> GameObject::submit_scene(std::string_view a_id, bool a_isPrefab) const
{
    return query<CueScriptSceneRequest, &CueScriptEngineApi::request_scene>(
        m_api, has_world_api(), asset_owner(), object_id(a_id), a_isPrefab ? 1u : 0u);
}

Result<CueScriptSceneRequest> GameObject::load_scene(std::string_view a_id) const
{
    return submit_scene(a_id, false);
}

Result<CueScriptSceneRequest> GameObject::spawn_prefab(std::string_view a_id) const
{
    return submit_scene(a_id, true);
}

Result<ScriptAssetStatus> GameObject::scene_load_status(CueScriptSceneRequest a_request) const
{
    auto result = query<std::uint32_t, &CueScriptEngineApi::scene_load_status>(m_api, has_world_api(), asset_owner(), a_request);
    if (!result.has_value())
    {
        return Result<ScriptAssetStatus>::failure(std::move(*result.try_error()));
    }
    return Result<ScriptAssetStatus>::success(static_cast<ScriptAssetStatus>(*result.try_value()));
}

Result<CueScriptSceneInstance> GameObject::loaded_scene(CueScriptSceneRequest a_request) const
{
    return query<CueScriptSceneInstance, &CueScriptEngineApi::loaded_scene>(m_api, has_world_api(), asset_owner(), a_request);
}

Result<void> GameObject::cancel_scene_load(CueScriptSceneRequest a_request) const
{
    return command<&CueScriptEngineApi::cancel_scene_load>(m_api, has_world_api(), asset_owner(), a_request);
}

Result<void> GameObject::unload_scene(CueScriptSceneInstance a_instance) const
{
    return command<&CueScriptEngineApi::unload_scene>(m_api, has_world_api(), asset_owner(), a_instance);
}
} // namespace cue

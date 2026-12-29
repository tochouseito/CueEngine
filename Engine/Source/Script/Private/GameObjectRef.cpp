#include <Script/GameObjectRef.h>

#include <array>
#include <utility>

#include <Math/Scalar.h>
#include <Script/AsyncRequests.h>
#include <Script/Behaviour.h>
#include <Script/Require.h>

namespace cue
{
GameObjectRef::GameObjectRef(Result<GameObject> a_object)
{
    if (const auto *object = a_object.try_value())
    {
        m_entity = object->handle();
    }
    else
    {
        m_error.emplace(std::move(*a_object.try_error()));
    }
}

GameObjectRef::GameObjectRef(CueScriptEntity a_entity) noexcept : m_entity(a_entity)
{
}

GameObjectRef::operator bool() const
{
    return m_entity.world != 0 && try_object().has_value();
}

Result<GameObject> GameObjectRef::try_object() const
{
    if (m_error)
    {
        return Result<GameObject>::failure(*m_error);
    }
    const auto *current = GameObject::current();
    if (!current)
    {
        return Result<GameObject>::failure({ErrorCategory::InvalidState, "GameObjectRef.callback_context"});
    }
    if (m_entity.world == 0 || m_entity.world != current->handle().world)
    {
        return Result<GameObject>::failure({ErrorCategory::InvalidArgument, "GameObjectRef.entity"});
    }
    return current->resolve(m_entity);
}

bool GameObjectRef::is_active() const
{
    return script::require(script::require(try_object()).is_active());
}

void GameObjectRef::set_active(bool a_isActive) const
{
    script::require(script::require(try_object()).set_active(a_isActive));
}

void GameObjectRef::destroy() const
{
    script::require(script::require(try_object()).destroy());
}

void GameObjectRef::set_parent(const GameObjectRef &a_parent) const
{
    const auto parent = script::require(a_parent.try_object());
    script::require(script::require(try_object()).set_parent(parent.handle()));
}

void GameObjectRef::clear_parent() const
{
    script::require(script::require(try_object()).set_parent());
}

GameObjectRef GameObjectRef::parent() const
{
    return GameObjectRef(script::require(script::require(try_object()).parent()));
}

math::floatTransform GameObjectRef::world_transform() const
{
    return script::require(script::require(try_object()).world_transform());
}

void GameObjectRef::set_main_camera() const
{
    script::require(script::require(try_object()).set_main_camera());
}

void GameObjectRef::set_material_float(int a_slot, std::string_view a_name, float a_value) const
{
    script::require(script::require(try_object()).set_material_float(a_slot, a_name, a_value));
}

void GameObjectRef::set_material_vector(int a_slot, std::string_view a_name, math::float2 a_value) const
{
    script::require(script::require(try_object()).set_material_vector(a_slot, a_name, a_value));
}

void GameObjectRef::set_material_vector(int a_slot, std::string_view a_name, math::float3 a_value) const
{
    script::require(script::require(try_object()).set_material_vector(a_slot, a_name, a_value));
}

void GameObjectRef::set_material_vector(int a_slot, std::string_view a_name, math::float4 a_value) const
{
    script::require(script::require(try_object()).set_material_vector(a_slot, a_name, a_value));
}

void GameObjectRef::set_material_color(int a_slot, std::string_view a_name, math::float4 a_value) const
{
    script::require(script::require(try_object()).set_material_color(a_slot, a_name, a_value));
}

void GameObjectRef::clear_material_parameter(int a_slot, std::string_view a_name) const
{
    script::require(script::require(try_object()).clear_material_parameter(a_slot, a_name));
}

void GameObjectRef::set_base_color(math::float4 a_color) const
{
    script::require(script::require(try_object()).set_base_color(
        std::array{a_color.x, a_color.y, a_color.z, a_color.w}));
}

void GameObjectRef::clear_base_color() const
{
    script::require(script::require(try_object()).set_base_color(std::nullopt));
}

void GameObjectRef::set_material(const ScriptLoadedAsset &a_asset) const
{
    if (a_asset.kind() != ScriptAssetKind::Material)
    {
        throw Error{ErrorCategory::InvalidArgument, "GameObjectRef.material_kind"};
    }
    script::require(script::require(try_object()).set_material(a_asset.m_request));
}

void GameObjectRef::clear_material() const
{
    script::require(script::require(try_object()).set_material({}));
    GameObject::CallbackScope::current()->m_script.m_asyncRequests.cancel_material_application(m_entity);
}

void GameObjectRef::set_material(const LoadedMaterial &a_asset) const
{
    set_material(a_asset.m_asset);
}

ScriptAssetRequest GameObjectRef::set_material_async(const MaterialRef &a_material, scriptAsyncError a_failed) const
{
    (void)script::require(try_object());
    auto &callback = *GameObject::CallbackScope::current();
    return callback.m_script.m_asyncRequests.apply_material(callback.object, m_entity, a_material.id,
                                                            std::move(a_failed));
}

void GameObjectRef::set_base_color_texture(const ScriptLoadedAsset &a_asset) const
{
    if (a_asset.kind() != ScriptAssetKind::Texture)
    {
        throw Error{ErrorCategory::InvalidArgument, "GameObjectRef.texture_kind"};
    }
    script::require(script::require(try_object()).set_base_color_texture(a_asset.m_request));
}

void GameObjectRef::clear_base_color_texture() const
{
    script::require(script::require(try_object()).clear_base_color_texture());
}

void GameObjectRef::set_base_color_texture(const LoadedTexture &a_asset) const
{
    set_base_color_texture(a_asset.m_asset);
}

CameraRef::CameraRef(Result<GameObject> a_object) : m_object(std::move(a_object))
{
}

CameraRef::operator bool() const
{
    return static_cast<bool>(m_object);
}

float CameraRef::vertical_fov_degrees() const
{
    const auto object = script::require(m_object.try_object());
    const auto projection = script::require(object.get_component<ScriptCamera>());
    return math::radians_to_degrees(projection.verticalFovRadians);
}

void CameraRef::set_vertical_fov_degrees(float a_degrees) const
{
    const auto object = script::require(m_object.try_object());
    auto projection = script::require(object.get_component<ScriptCamera>());
    projection.verticalFovRadians = math::degrees_to_radians(a_degrees);
    script::require(object.set_camera(projection));
}
} // namespace cue

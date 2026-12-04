#include <ScriptRuntime/ScriptSystem.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>

#if defined(TRACY_ENABLE)
#include <tracy/Tracy.hpp>
#endif

#include <Assets/ResourceManager.h>
#include <Foundation/Utf8.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Scene.h>

namespace cue
{
namespace
{
/// @brief Callback の固定長診断を例外なしで組み立てる
CueScriptStatus status(std::uint32_t a_code, std::string_view a_message = {}) noexcept
{
    CueScriptStatus result{};
    result.code = a_code;
    const auto length = (std::min)(a_message.size(), sizeof(result.message) - 1);
    if (length)
        std::memcpy(result.message, a_message.data(), length);
    return result;
}
/// @brief Engine の Result を境界内で固定長の Status へ変換する
CueScriptStatus status(const Error &a_error) noexcept
{
    return status(a_error.category == ErrorCategory::Fatal             ? 3u
                  : a_error.category == ErrorCategory::PlatformFailure ? 2u
                                                                       : 1u,
                  a_error.operation);
}
/// @brief Game Module の Status を所有 Result へ変換する
Result<void> checked(CueScriptStatus a_status)
{
    if (a_status.code == 0)
        return Result<void>::success();
    const auto end = std::find(std::begin(a_status.message), std::end(a_status.message), '\0');
    return Result<void>::failure({a_status.code == 1   ? ErrorCategory::InvalidArgument
                                  : a_status.code == 2 ? ErrorCategory::PlatformFailure
                                                       : ErrorCategory::Fatal,
                                  "Script:" + std::string(a_status.message, end), a_status.code});
}
/// @brief World を借用せず、ABI の値から内部 Handle を復元する
EntityHandle entity(CueScriptEntity a_value) noexcept
{
    return {a_value.world, a_value.index, a_value.generation};
}
/// @brief World の生 Pointer を渡さず Handle の値だけを複写する
CueScriptEntity entity(EntityHandle a_value) noexcept
{
    return {a_value.world, a_value.index, a_value.generation};
}
/// @brief 型付き Property を ABI の固定幅値へ変換する
CueScriptPropertyValue property_value(const ScriptPropertyValue &a_value) noexcept
{
    return {static_cast<std::uint32_t>(a_value.kind), a_value.number, a_value.boolean ? 1u : 0u};
}
/// @brief 文字列を Callback 中だけ借用する
CueScriptString text(std::string_view a_value) noexcept
{
    return {a_value.data(), static_cast<std::uint32_t>(a_value.size())};
}
} // namespace

Result<void> ScriptComponent::set_scripts(std::vector<ScriptDescriptor> a_scripts)
{
    if (a_scripts.size() > k_maxScriptsPerObject)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptComponent.limit"});
    for (std::size_t index = 0; index < a_scripts.size(); ++index)
    {
        auto valid = validate_script(a_scripts[index]);
        if (!valid.has_value())
            return valid;
        for (std::size_t previous = 0; previous < index; ++previous)
            if (a_scripts[previous].instanceId == a_scripts[index].instanceId)
                return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptComponent.duplicate"});
    }
    m_scripts = std::move(a_scripts);
    return Result<void>::success();
}
const std::vector<ScriptDescriptor> &ScriptComponent::scripts() const noexcept
{
    return m_scripts;
}

struct ScriptSystem::State final
{
    struct Record final
    {
        EntityHandle entity;
        ScriptDescriptor descriptor;
        CueScriptInstance token = 0;
        bool hasStarted = false;
        bool hasStopped = false;
        bool isReady = false;
        bool isActive = false;
    };
    struct Desired final
    {
        EntityHandle entity;
        ScriptDescriptor descriptor;
        bool isActive;
    };
    /// @brief 同じ Scene Instance に属する Script の Asset 参照を、Entity の寿命と分けて保持する
    struct SceneAssetRequests final
    {
        SceneInstanceHandle scene;
        std::unordered_map<std::uint64_t, ResourceRequest> references;
    };

    // Module は最初に宣言し、全 Token と Callback の保持値より後に破棄する
    std::unique_ptr<RuntimeGameModule> module;
    std::vector<Record> records;
    scriptDiagnosticCallback reportCallback;
    World *world = nullptr;
    World *callbackWorld = nullptr;
    bool isRunning = false;
    bool isBusy = false;
    bool isUpdateCallback = false;
    CueScriptEngineApi engine{};
    ResourceManager *assets = nullptr;
    std::list<SceneAssetRequests> assetScopes;
    std::uint64_t nextAssetRequest = 1;
    GameInputFrame input;

    /// @brief Game Callback の間だけ World API を有効にし、例外の経路でも借用を解除する
    class CallbackScope final
    {
      public:
        /// @brief 呼出し対象の World を一時的に借用する
        CallbackScope(State &a_state, World &a_world, bool a_isUpdate = false) noexcept : m_state(a_state)
        {
            m_state.callbackWorld = &a_world;
            m_state.isUpdateCallback = a_isUpdate;
        }
        /// @brief Callback の外では Engine API の利用を拒否する
        ~CallbackScope()
        {
            m_state.callbackWorld = nullptr;
            m_state.isUpdateCallback = false;
        }

      private:
        State &m_state;
    };

    /// @brief 失効した Context と誤 Thread を ABI の入口で検証する
    static World *callback_world(void *a_context) noexcept
    {
        auto *state = static_cast<State *>(a_context);
        if (!state || !state->callbackWorld)
            return nullptr;
        return state->callbackWorld;
    }
    /// @brief Callback の間だけ、全 Script に共通な入力を ABI の固定幅値で返す
    static CueScriptStatus CUE_SCRIPT_CALL read_input(void *a_context, CueScriptInput *a_output) noexcept
    {
        if (!callback_world(a_context) || !a_output)
        {
            return status(1, "Script.callback_context");
        }
        const auto &state = *static_cast<State *>(a_context);
        *a_output = {};
        if (!state.isUpdateCallback)
        {
            return status(0);
        }
        const auto &input = state.input;
        std::ranges::copy(input.keys, a_output->keys);
        std::ranges::copy(input.buttons, a_output->buttons);
        a_output->mouseDeltaX = input.mouseDeltaX;
        a_output->mouseDeltaY = input.mouseDeltaY;
        a_output->wheelX = input.wheelX;
        a_output->wheelY = input.wheelY;
        a_output->isCaptured = input.isCaptured ? 1u : 0u;
        return status(0);
    }
    /// @brief 削除済み・世代変更済みの Scene だけの共有参照を Owner Thread で解放する
    [[nodiscard]] Result<void> release_dead_scene_assets(World &a_world)
    {
        auto scope = assetScopes.begin();
        while (scope != assetScopes.end())
        {
            const auto alive = a_world.is_alive(scope->scene);
            if (!alive.has_value())
                return Result<void>::failure(*alive.try_error());
            if (!*alive.try_value())
                scope = assetScopes.erase(scope);
            else
                ++scope;
        }
        return Result<void>::success();
    }
    /// @brief 通常要求を呼出し元 Scene に登録し、同じ ID の先読みを使用できるようにする
    static CueScriptStatus CUE_SCRIPT_CALL request_asset(void *a_context, CueScriptEntity a_entity,
                                                           CueScriptString a_id, std::uint32_t a_kind,
                                                           CueScriptAssetRequest *a_request) noexcept
    {
        return submit_asset(a_context, a_entity, a_id, a_kind, a_request, ResourceRequestPriority::Demand);
    }
    /// @brief Scene の終了時に解放する参照として、低優先度の先読みを登録する
    static CueScriptStatus CUE_SCRIPT_CALL prefetch_asset(void *a_context, CueScriptEntity a_entity,
                                                            CueScriptString a_id, std::uint32_t a_kind,
                                                            CueScriptAssetRequest *a_request) noexcept
    {
        return submit_asset(a_context, a_entity, a_id, a_kind, a_request, ResourceRequestPriority::Prefetch);
    }
    /// @brief ABI の種別と世代を確認し、Scene の参照 ID を公開する
    static CueScriptStatus submit_asset(void *a_context, CueScriptEntity a_entity, CueScriptString a_id,
                                         std::uint32_t a_kind, CueScriptAssetRequest *a_request,
                                         ResourceRequestPriority a_priority) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_request)
                return status(1, "Script.callback_context");
            auto &state = *static_cast<State *>(a_context);
            if (!state.assets)
                return status(1, "Script.assets_unavailable");
            if (!a_id.data || a_id.size == 0 || a_id.size > 256 || state.nextAssetRequest == 0)
                return status(1, "Script.asset_request.arguments");

            AssetKind kind;
            switch (a_kind)
            {
            case CUE_SCRIPT_ASSET_TEXTURE:
                kind = AssetKind::Texture;
                break;
            case CUE_SCRIPT_ASSET_MATERIAL:
                kind = AssetKind::Material;
                break;
            case CUE_SCRIPT_ASSET_MODEL:
                kind = AssetKind::Model;
                break;
            default:
                return status(1, "Script.asset_request.kind");
            }
            const auto scene = world->scene_instance(entity(a_entity));
            if (!scene.has_value())
                return status(*scene.try_error());
            const auto id = AssetId::parse({a_id.data, a_id.size}, kind);
            if (!id.has_value())
                return status(*id.try_error());
            auto request = state.assets->request(*id.try_value(), a_priority);
            if (!request.has_value())
                return status(*request.try_error());

            auto scope = std::ranges::find(state.assetScopes, *scene.try_value(), &SceneAssetRequests::scene);
            if (scope == state.assetScopes.end())
            {
                state.assetScopes.push_back({*scene.try_value(), {}});
                scope = std::prev(state.assetScopes.end());
            }
            const auto value = state.nextAssetRequest;
            scope->references.emplace(value, request.take_value());
            ++state.nextAssetRequest;
            *a_request = {scene.try_value()->world, value};
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.asset_request.exception");
        }
    }
    /// @brief Request を作った Scene と同じ世代からの操作だけを受け付ける
    [[nodiscard]] static Result<SceneAssetRequests *> asset_scope(void *a_context, CueScriptEntity a_entity,
                                                                  CueScriptAssetRequest a_request)
    {
        using scopeResult = Result<SceneAssetRequests *>;
        auto *world = callback_world(a_context);
        if (!world)
            return scopeResult::failure({ErrorCategory::InvalidState, "Script.callback_context"});
        const auto scene = world->scene_instance(entity(a_entity));
        if (!scene.has_value())
            return scopeResult::failure(*scene.try_error());
        if (a_request.world != scene.try_value()->world || a_request.value == 0)
            return scopeResult::failure({ErrorCategory::InvalidArgument, "Script.asset_request.handle"});
        auto &scopes = static_cast<State *>(a_context)->assetScopes;
        auto found = std::ranges::find(scopes, *scene.try_value(), &SceneAssetRequests::scene);
        if (found == scopes.end())
            return scopeResult::failure({ErrorCategory::InvalidArgument, "Script.asset_request.handle"});
        return scopeResult::success(&*found);
    }
    /// @brief 完了を待たず、CPU Asset の状態を ABI の固定幅値で返す
    static CueScriptStatus CUE_SCRIPT_CALL asset_status(void *a_context, CueScriptEntity a_entity,
                                                          CueScriptAssetRequest a_request, std::uint32_t *a_value) noexcept
    {
        try
        {
            if (!a_value)
                return status(1, "Script.asset_status.output");
            const auto scope = asset_scope(a_context, a_entity, a_request);
            if (!scope.has_value())
                return status(*scope.try_error());
            const auto &references = (*scope.try_value())->references;
            const auto found = references.find(a_request.value);
            if (found == references.end())
                return status(1, "Script.asset_request.handle");
            switch (found->second.status())
            {
            case ResourceRequestStatus::Loading:
                *a_value = CUE_SCRIPT_ASSET_LOADING;
                break;
            case ResourceRequestStatus::Ready:
                *a_value = CUE_SCRIPT_ASSET_READY;
                break;
            case ResourceRequestStatus::Failed:
                *a_value = CUE_SCRIPT_ASSET_FAILED;
                break;
            case ResourceRequestStatus::Cancelled:
                *a_value = CUE_SCRIPT_ASSET_CANCELLED;
                break;
            }
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.asset_status.exception");
        }
    }
    /// @brief 指定 Scene の参照だけを取り消すか破棄し、例外を ABI の外へ出さない
    static CueScriptStatus finish_asset(void *a_context, CueScriptEntity a_entity, CueScriptAssetRequest a_request,
                                        bool a_release) noexcept
    {
        try
        {
            const auto scope = asset_scope(a_context, a_entity, a_request);
            if (!scope.has_value())
                return status(*scope.try_error());
            auto &references = (*scope.try_value())->references;
            const auto found = references.find(a_request.value);
            if (found == references.end())
                return status(1, "Script.asset_request.handle");
            if (a_release)
                references.erase(found);
            else
                found->second.cancel();
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.asset_release.exception");
        }
    }
    /// @brief 参照 ID は維持し、読込結果の所有だけを取り消す
    static CueScriptStatus CUE_SCRIPT_CALL cancel_asset(void *a_context, CueScriptEntity a_entity,
                                                          CueScriptAssetRequest a_request) noexcept
    {
        return finish_asset(a_context, a_entity, a_request, false);
    }
    /// @brief 参照 ID と読込結果の所有を同時に手放す
    static CueScriptStatus CUE_SCRIPT_CALL release_asset(void *a_context, CueScriptEntity a_entity,
                                                           CueScriptAssetRequest a_request) noexcept
    {
        return finish_asset(a_context, a_entity, a_request, true);
    }
    /// @brief Scene の所有権と Texture の読込状態を照合し、対象 Mesh へ独立した参照を渡す
    static CueScriptStatus CUE_SCRIPT_CALL set_base_color_texture(void *a_context, CueScriptEntity a_owner,
                                                                    CueScriptEntity a_target,
                                                                    CueScriptAssetRequest a_request) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world)
                return status(1, "Script.callback_context");
            if (!static_cast<State *>(a_context)->assets)
                return status(1, "Script.assets_unavailable");
            const auto target = entity(a_target);
            const auto ownerScene = world->scene_instance(entity(a_owner));
            const auto targetScene = world->scene_instance(target);
            if (!ownerScene.has_value())
                return status(*ownerScene.try_error());
            if (!targetScene.has_value())
                return status(*targetScene.try_error());
            if (*ownerScene.try_value() != *targetScene.try_value())
                return status(1, "Script.texture.target_scene");
            auto mesh = world->get_component<MeshRendererComponent>(target);
            if (!mesh.has_value())
                return status(*mesh.try_error());

            if (a_request.world == 0 && a_request.value == 0)
            {
                (*mesh.try_value())->set_base_color_texture({});
                return status(0);
            }
            const auto scope = asset_scope(a_context, a_owner, a_request);
            if (!scope.has_value())
                return status(*scope.try_error());
            const auto &references = (*scope.try_value())->references;
            const auto found = references.find(a_request.value);
            if (found == references.end())
                return status(1, "Script.asset_request.handle");
            const auto loaded = found->second.poll();
            if (!loaded.has_value())
                return status(*loaded.try_error());
            if (!*loaded.try_value())
                return status(1, "Script.texture.loading");
            const auto *texture = std::get_if<std::shared_ptr<const TextureResource>>(&**loaded.try_value());
            if (!texture || !*texture)
                return status(1, "Script.texture.kind");
            (*mesh.try_value())->set_base_color_texture(*texture);
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.texture.exception");
        }
    }
    /// @brief 例外を DLL の外へ出さず、生存を世代付き Handle で検証する
    static CueScriptStatus CUE_SCRIPT_CALL is_alive(void *a_context, CueScriptEntity a_entity,
                                                    std::uint32_t *a_alive) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_alive)
                return status(1, "Script.callback_context");
            auto result = world->is_alive(entity(a_entity));
            if (!result.has_value())
                return status(*result.try_error());
            *a_alive = *result.try_value() ? 1u : 0u;
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.is_alive.exception");
        }
    }
    /// @brief Component を呼出中だけ借用し、数学型の所有値を ABI へ複写する
    static CueScriptStatus CUE_SCRIPT_CALL get_transform(void *a_context, CueScriptEntity a_entity,
                                                         CueScriptTransform *a_value) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_value)
                return status(1, "Script.callback_context");
            auto component = world->get_component<TransformComponent>(entity(a_entity));
            if (!component.has_value())
                return status(*component.try_error());
            const auto value = (*component.try_value())->local();
            *a_value = {{value.position.x, value.position.y, value.position.z},
                        {value.rotation.x, value.rotation.y, value.rotation.z, value.rotation.w},
                        {value.scale.x, value.scale.y, value.scale.z}};
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.get_transform.exception");
        }
    }

    /// @brief 投影設定を固定幅の値で返し、Camera の内部型を Module に公開しない
    static CueScriptStatus CUE_SCRIPT_CALL get_camera(void *a_context, CueScriptEntity a_entity,
                                                      CueScriptCamera *a_value) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_value)
            {
                return status(1, "Script.callback_context");
            }
            auto component = world->get_component<CameraComponent>(entity(a_entity));
            if (!component.has_value())
            {
                return status(*component.try_error());
            }
            const auto &projection = (*component.try_value())->projection();
            *a_value = {projection.verticalFovRadians, projection.nearClip, projection.farClip};
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.get_camera.exception");
        }
    }

    /// @brief Asset ID の値だけを ABI Buffer へ複写する。切り詰めた ID は返さない
    static CueScriptStatus CUE_SCRIPT_CALL get_mesh_renderer(void *a_context, CueScriptEntity a_entity,
                                                             CueScriptMeshRenderer *a_value) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_value)
            {
                return status(1, "Script.callback_context");
            }
            auto component = world->get_component<MeshRendererComponent>(entity(a_entity));
            if (!component.has_value())
            {
                return status(*component.try_error());
            }
            const auto id = (*component.try_value())->mesh_id();
            if (id.empty() || id.size() > sizeof(a_value->assetId))
            {
                return status(1, "Script.get_mesh_renderer.asset");
            }
            std::memcpy(a_value->assetId, id.data(), id.size());
            a_value->assetIdSize = static_cast<std::uint32_t>(id.size());
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.get_mesh_renderer.exception");
        }
    }

    /// @brief Entity から同じ World 内の Scene Instance を解決する
    static CueScriptStatus CUE_SCRIPT_CALL get_scene_instance(void *a_context, CueScriptEntity a_entity,
                                                               CueScriptSceneInstance *a_scene) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_scene)
            {
                return status(1, "Script.callback_context");
            }
            auto result = world->scene_instance(entity(a_entity));
            if (!result.has_value())
            {
                return status(*result.try_error());
            }
            const auto &scene = *result.try_value();
            *a_scene = {scene.world, scene.index, scene.generation};
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.get_scene_instance.exception");
        }
    }

    /// @brief 現在有効で初期化済みの割当だけを照合し、Module 内の Token を返す
    static CueScriptStatus CUE_SCRIPT_CALL find_script(void *a_context, CueScriptEntity a_entity,
                                                        CueScriptString a_type, CueScriptString a_instance,
                                                        CueScriptInstance *a_token) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_token || !a_type.data || !a_type.size || a_type.size > 128 ||
                (a_instance.size && (!a_instance.data || a_instance.size != 36)))
            {
                return status(1, "Script.lookup.arguments");
            }
            const auto handle = entity(a_entity);
            const auto active = world->is_active(handle);
            const auto component = world->get_component<ScriptComponent>(handle);
            if (!active.has_value() || !*active.try_value() || !component.has_value() ||
                !(*component.try_value())->is_active())
            {
                return status(1, "Script.lookup.inactive_or_missing");
            }
            const std::string_view type(a_type.data, a_type.size);
            const std::string_view id = a_instance.size ? std::string_view(a_instance.data, a_instance.size)
                                                        : std::string_view{};
            const ScriptDescriptor *match = nullptr;
            for (const auto &script : (*component.try_value())->scripts())
            {
                if (script.typeId == type && (id.empty() || script.instanceId == id))
                {
                    if (match)
                    {
                        return status(1, "Script.lookup.ambiguous");
                    }
                    match = &script;
                }
            }
            if (!match || !match->isEnabled)
            {
                return status(1, "Script.lookup.inactive_or_missing");
            }
            const auto &records = static_cast<State *>(a_context)->records;
            const auto found = std::find_if(records.begin(), records.end(), [&](const Record &a_record)
            {
                return a_record.entity == handle && a_record.descriptor.typeId == type &&
                       a_record.descriptor.instanceId == match->instanceId && a_record.isReady && !a_record.hasStopped;
            });
            if (found == records.end())
            {
                return status(1, "Script.lookup.not_ready");
            }
            *a_token = found->token;
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.lookup.exception");
        }
    }
    /// @brief Math の検証を通して Transform を変更し、次の World 同期で行列を確定する
    static CueScriptStatus CUE_SCRIPT_CALL set_transform(void *a_context, CueScriptEntity a_entity,
                                                         const CueScriptTransform *a_value) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_value)
                return status(1, "Script.callback_context");
            auto component = world->get_component<TransformComponent>(entity(a_entity));
            if (!component.has_value())
                return status(*component.try_error());
            auto result = (*component.try_value())
                              ->set_local({{a_value->position[0], a_value->position[1], a_value->position[2]},
                                           {a_value->rotation[0], a_value->rotation[1], a_value->rotation[2],
                                            a_value->rotation[3]},
                                           {a_value->scale[0], a_value->scale[1], a_value->scale[2]}});
            return result.has_value() ? status(0) : status(*result.try_error());
        }
        catch (...)
        {
            return status(3, "Script.set_transform.exception");
        }
    }

    /// @brief 現在の Local 値に変更を適用し、全成分の検証に成功してから ECS へ反映する
    static CueScriptStatus CUE_SCRIPT_CALL change_transform(void *a_context, CueScriptEntity a_entity,
                                                           const CueScriptTransformChange *a_change) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_change)
            {
                return status(1, "Script.change_transform.context");
            }
            constexpr float math::float3::*k_axes[]{&math::float3::x, &math::float3::y, &math::float3::z};
            if (a_change->field > CUE_SCRIPT_TRANSFORM_SCALE || a_change->axis >= std::size(k_axes) ||
                a_change->operation > CUE_SCRIPT_TRANSFORM_TRANSLATE ||
                (a_change->operation == CUE_SCRIPT_TRANSFORM_TRANSLATE && a_change->field != CUE_SCRIPT_TRANSFORM_POSITION))
            {
                return status(1, "Script.change_transform.arguments");
            }
            auto found = world->get_component<TransformComponent>(entity(a_entity));
            if (!found.has_value())
            {
                return status(*found.try_error());
            }
            auto &component = **found.try_value();
            auto next = component.local();
            if (a_change->operation == CUE_SCRIPT_TRANSFORM_TRANSLATE)
            {
                const auto &offset = a_change->value;
                next.position = next.position + math::float3{offset[0], offset[1], offset[2]};
            }
            else
            {
                auto &vector = a_change->field == CUE_SCRIPT_TRANSFORM_POSITION ? next.position : next.scale;
                auto &axis = vector.*k_axes[a_change->axis];
                const float value = a_change->value[0];
                switch (a_change->operation)
                {
                case CUE_SCRIPT_TRANSFORM_SET:
                    axis = value;
                    break;
                case CUE_SCRIPT_TRANSFORM_ADD:
                    axis += value;
                    break;
                case CUE_SCRIPT_TRANSFORM_MULTIPLY:
                    axis *= value;
                    break;
                }
            }
            auto applied = component.set_local(next);
            return applied.has_value() ? status(0) : status(*applied.try_error());
        }
        catch (...)
        {
            return status(3, "Script.change_transform.exception");
        }
    }
    /// @brief SceneInstance を明示して同名 Object の別 Instance 混同を防ぐ
    static CueScriptStatus CUE_SCRIPT_CALL find_by_name(void *a_context, CueScriptSceneInstance a_instance,
                                                        CueScriptString a_name, CueScriptEntity *a_entity) noexcept
    {
        try
        {
            auto *world = callback_world(a_context);
            if (!world || !a_entity || !a_name.data || a_name.size == 0 || a_name.size > 1024)
                return status(1, "Script.find.arguments");
            auto found = world->find_by_name({a_instance.world, a_instance.index, a_instance.generation},
                                             std::string_view(a_name.data, a_name.size));
            if (!found.has_value())
                return status(*found.try_error());
            *a_entity = entity(*found.try_value());
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.find.exception");
        }
    }
    /// @brief 明示要求の診断だけを Host の配送先へ送る。File / Platform 出力を直接決めない
    static CueScriptStatus CUE_SCRIPT_CALL report(void *a_context, std::uint32_t a_severity,
                                                  CueScriptString a_message) noexcept
    {
        try
        {
            if (!callback_world(a_context) || !a_message.data || a_message.size > 4096 || a_severity > 3)
                return status(1, "Script.report.arguments");
            std::string message(a_message.data, a_message.size);
            if (!is_valid_utf8_text(message))
                return status(1, "Script.report.text");
            auto &state = *static_cast<State *>(a_context);
            if (!state.reportCallback)
                return status(1, "Script.report.not_configured");
            state.reportCallback(a_severity, message);
            return status(0);
        }
        catch (...)
        {
            return status(3, "Script.report.exception");
        }
    }
    /// @brief Module が所有する不変の型定義を参照する
    [[nodiscard]] const ScriptTypeDescriptor *find_type(std::string_view a_typeId) const
    {
        const auto &types = module->types();
        const auto type = std::find_if(types.begin(), types.end(),
                                       [&](const auto &a_type) { return a_type.typeId == a_typeId; });
        return type == types.end() ? nullptr : &*type;
    }

    /// @brief 既定値を補完し、型不一致や未知 Property を実行前に検出する
    Result<ScriptDescriptor> resolve(const ScriptDescriptor &a_descriptor) const
    {
        const auto *type = find_type(a_descriptor.typeId);
        if (!type)
        {
            return Result<ScriptDescriptor>::failure(
                {ErrorCategory::InvalidArgument, "Script.type_missing:" + a_descriptor.typeId});
        }
        auto valid = validate_script_binding(a_descriptor, *type);
        if (!valid.has_value())
            return Result<ScriptDescriptor>::failure(*valid.try_error());
        auto resolved = a_descriptor;
        resolved.schemaVersion = type->schemaVersion;
        resolved.properties.clear();
        for (const auto &property : type->properties)
        {
            const auto value =
                std::find_if(a_descriptor.properties.begin(), a_descriptor.properties.end(),
                             [&](const auto &a_value) { return a_value.propertyId == property.propertyId; });
            resolved.properties.push_back(value != a_descriptor.properties.end() ? *value : property.default_value());
        }
        return Result<ScriptDescriptor>::success(std::move(resolved));
    }
    /// @brief 停止失敗でも destroy へ進み、Token を二重に呼ばない
    Result<void> release(Record &a_record, World &a_world)
    {
        std::optional<Error> failure;
        const auto &api = module->api();
        CallbackScope scope(*this, a_world);
        if (a_record.hasStarted && !a_record.hasStopped)
        {
            a_record.hasStopped = true;
            auto stopped = checked(api.stop(api.context, a_record.token, &engine, entity(a_record.entity)));
            if (!stopped.has_value())
                failure = *stopped.try_error();
        }
        if (a_record.token)
        {
            auto destroyed = checked(api.destroy(api.context, a_record.token));
            if (destroyed.has_value())
                a_record.token = 0;
            else
                module->retain_until_process_exit();
            if (!destroyed.has_value() && !failure)
                failure = *destroyed.try_error();
        }
        return failure ? Result<void>::failure(*failure) : Result<void>::success();
    }
    /// @brief Component の借用を終えてから Game を呼ぶため、所有 Snapshot を先に構築する
    Result<std::vector<Desired>> desired(World &a_world)
    {
        auto handles = a_world.entities();
        if (!handles.has_value())
            return Result<std::vector<Desired>>::failure(*handles.try_error());
        std::vector<Desired> result;
        for (auto handle : *handles.try_value())
        {
            auto component = a_world.get_component<ScriptComponent>(handle);
            if (!component.has_value())
            {
                if (component.try_error()->operation == "World.component_missing")
                    continue;
                return Result<std::vector<Desired>>::failure(*component.try_error());
            }
            auto active = a_world.is_active(handle);
            if (!active.has_value())
                return Result<std::vector<Desired>>::failure(*active.try_error());
            for (const auto &script : (*component.try_value())->scripts())
            {
                auto resolved = resolve(script);
                if (!resolved.has_value())
                    return Result<std::vector<Desired>>::failure(*resolved.try_error());
                const bool enabled = *active.try_value() && (*component.try_value())->is_active() && script.isEnabled;
                result.push_back({handle, resolved.take_value(), enabled});
            }
        }
        return Result<std::vector<Desired>>::success(std::move(result));
    }
    /// @brief 型と割当 ID を照合し、既存 Instance の Property だけを更新する
    Result<void> reconcile(World &a_world, const std::vector<Desired> &a_desired)
    {
        const auto &api = module->api();
        // ABI Token を作る前に配列を確保し、確保失敗で所有 Token を失わない
        records.reserve(records.size() + a_desired.size());
        for (std::size_t index = records.size(); index > 0; --index)
        {
            auto &record = records[index - 1];
            const auto found = std::find_if(a_desired.begin(), a_desired.end(),
                                            [&](const Desired &a_value)
                                            {
                                                return a_value.entity == record.entity &&
                                                       a_value.descriptor.instanceId == record.descriptor.instanceId &&
                                                       a_value.descriptor.typeId == record.descriptor.typeId;
                                            });
            if (found == a_desired.end())
            {
                auto removed = release(record, a_world);
                records.erase(records.begin() + static_cast<std::ptrdiff_t>(index - 1));
                if (!removed.has_value())
                    return removed;
            }
            else if (record.isActive != found->isActive)
            {
                auto changed = checked(api.set_active(api.context, record.token, found->isActive ? 1u : 0u));
                if (!changed.has_value())
                {
                    return changed;
                }
                record.isActive = found->isActive;
            }
        }
        for (const auto &desired : a_desired)
        {
            auto record = std::find_if(records.begin(), records.end(),
                                       [&](const Record &a_record)
                                       {
                                           return a_record.entity == desired.entity &&
                                                  a_record.descriptor.instanceId == desired.descriptor.instanceId;
                                       });
            bool isNew = record == records.end();
            if (isNew)
            {
                Record candidate{desired.entity, desired.descriptor};
                const auto &types = module->types();
                const auto type = std::find_if(types.begin(), types.end(), [&](const auto &a_type)
                                               { return a_type.typeId == desired.descriptor.typeId; });
                auto created = checked(
                    api.create(api.context, static_cast<std::uint32_t>(type - types.begin()), &candidate.token));
                if (!created.has_value())
                {
                    if (candidate.token)
                    {
                        auto cleanup = api.destroy(api.context, candidate.token);
                        (void)cleanup;
                    }
                    return created;
                }
                if (!candidate.token)
                    return Result<void>::failure({ErrorCategory::Fatal, "Script.create.invalid_token"});
                records.push_back(std::move(candidate));
                record = records.end() - 1;
            }
            if (isNew || record->descriptor.properties != desired.descriptor.properties)
            {
                for (const auto &property : desired.descriptor.properties)
                {
                    // create は既定値を適用済み。初回は上書きが必要な設定だけを渡す
                    if (isNew)
                    {
                        const auto &types = module->types();
                        const auto type = std::find_if(types.begin(), types.end(), [&](const auto &a_type)
                                                       { return a_type.typeId == desired.descriptor.typeId; });
                        const auto initial =
                            std::find_if(type->properties.begin(), type->properties.end(), [&](const auto &a_property)
                                         { return a_property.propertyId == property.propertyId; });
                        if ((property.kind == ScriptPropertyKind::Number &&
                             property.number == initial->defaultNumber) ||
                            (property.kind == ScriptPropertyKind::Boolean &&
                             property.boolean == initial->defaultBoolean))
                            continue;
                    }
                    auto set = checked(api.set_property(api.context, record->token, text(property.propertyId),
                                                        property_value(property)));
                    if (!set.has_value())
                        return set;
                }
                record->descriptor = desired.descriptor;
            }
            if (desired.isActive && !record->hasStarted)
            {
                if (!record->isActive)
                {
                    auto changed = checked(api.set_active(api.context, record->token, 1u));
                    if (!changed.has_value())
                    {
                        return changed;
                    }
                    record->isActive = true;
                }
                record->hasStarted = true;
                CallbackScope scope(*this, a_world);
                auto started = checked(api.start(api.context, record->token, &engine, entity(record->entity)));
                if (!started.has_value())
                    return started;
                record->isReady = true;
            }
        }
        return Result<void>::success();
    }
};

ScriptSystem::ScriptSystem(CreateToken, std::unique_ptr<State> a_state) noexcept : m_state(std::move(a_state))
{
}
ScriptSystem::~ScriptSystem()
{
    // World の通常停止は stop を含む。異常経路でも Module より先に残存 Token を回収する
    const auto &api = m_state->module->api();
    for (auto &record : m_state->records)
        if (record.token)
        {
            auto destroyed = api.destroy(api.context, record.token);
            if (destroyed.code != 0)
                m_state->module->retain_until_process_exit();
        }
}
Result<std::unique_ptr<ScriptSystem>> ScriptSystem::create(std::unique_ptr<RuntimeGameModule> a_module,
                                                           scriptDiagnosticCallback a_report,
                                                           ResourceManager *a_assets)
{
    using SystemResult = Result<std::unique_ptr<ScriptSystem>>;
    try
    {
        if (!a_module)
            return SystemResult::failure({ErrorCategory::InvalidArgument, "ScriptSystem.module"});
        auto owner = a_module->check_owner();
        if (!owner.has_value())
            return SystemResult::failure(*owner.try_error());
        auto state = std::make_unique<State>();
        state->module = std::move(a_module);
        state->reportCallback = std::move(a_report);
        state->assets = a_assets;
        const auto version = state->module->api().abiVersion;
        auto apiSize = sizeof(CueScriptEngineApi);
        if (version == CUE_SCRIPT_ABI_VERSION_2)
            apiSize = offsetof(CueScriptEngineApi, change_transform);
        else if (version == CUE_SCRIPT_ABI_VERSION_3)
            apiSize = offsetof(CueScriptEngineApi, request_asset);
        else if (version == CUE_SCRIPT_ABI_VERSION_4)
            apiSize = offsetof(CueScriptEngineApi, set_base_color_texture);
        else if (version <= CUE_SCRIPT_ABI_VERSION_6)
        {
            apiSize = offsetof(CueScriptEngineApi, prefetch_asset);
        }
        else if (version == CUE_SCRIPT_ABI_VERSION_7)
        {
            apiSize = offsetof(CueScriptEngineApi, read_input);
        }
        state->engine = {version, static_cast<std::uint32_t>(apiSize), state.get(), State::is_alive,
                         State::get_transform, State::set_transform, State::find_by_name, State::report,
                         State::get_camera, State::get_mesh_renderer, State::find_script, State::get_scene_instance,
                         State::change_transform, State::request_asset, State::asset_status, State::cancel_asset,
                         State::release_asset, State::set_base_color_texture, State::prefetch_asset, State::read_input};
        return SystemResult::success(std::make_unique<ScriptSystem>(CreateToken{}, std::move(state)));
    }
    catch (...)
    {
        return SystemResult::failure({ErrorCategory::Fatal, "ScriptSystem.create.exception"});
    }
}
Result<void> ScriptSystem::initialize(World &a_world)
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
        return owner;
    if (m_state->world || m_state->isBusy)
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.initialize.lifecycle"});
    ScopedFlag busy(m_state->isBusy);
    m_state->world = &a_world;
    m_state->isRunning = true;
    auto desired = m_state->desired(a_world);
    if (!desired.has_value())
        return Result<void>::failure(*desired.try_error());
    return m_state->reconcile(a_world, *desired.try_value());
}
void ScriptSystem::set_input_frame(const GameInputFrame &a_input) noexcept
{
    m_state->input = a_input;
}

Result<void> ScriptSystem::update(World &a_world, const WorldUpdateContext &a_context)
{
#if defined(TRACY_ENABLE)
    ZoneNamedN(scriptUpdate, "ScriptSystem.Update", true);
#endif
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
        return owner;
    if (m_state->world != &a_world || !m_state->isRunning || m_state->isBusy)
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.update.lifecycle"});
    ScopedFlag busy(m_state->isBusy);
    const auto released = m_state->release_dead_scene_assets(a_world);
    if (!released.has_value())
        return Result<void>::failure(*released.try_error());
    auto desired = m_state->desired(a_world);
    if (!desired.has_value())
        return Result<void>::failure(*desired.try_error());
    auto reconciled = m_state->reconcile(a_world, *desired.try_value());
    if (!reconciled.has_value())
        return reconciled;
    const auto &api = m_state->module->api();
#if defined(TRACY_ENABLE)
    ZoneNamedN(dispatchUpdates, "ScriptSystem.DispatchUpdates", true);
#endif
    for (const auto &item : *desired.try_value())
    {
        if (!item.isActive)
            continue;
        const auto record = std::find_if(
            m_state->records.begin(), m_state->records.end(), [&](const auto &a_record)
            { return a_record.entity == item.entity && a_record.descriptor.instanceId == item.descriptor.instanceId; });
        State::CallbackScope scope(*m_state, a_world, true);
        const auto callback = [&]
        {
#if defined(TRACY_ENABLE)
            ZoneScopedN("Script.UpdateCallback");
#endif
            return api.update(api.context, record->token, &m_state->engine, entity(item.entity),
                              {a_context.deltaTime.count(), a_context.tick});
        }();
        auto result = checked(callback);
        if (!result.has_value())
            return result;
    }
    return Result<void>::success();
}
Result<void> ScriptSystem::shutdown(World &a_world)
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
        return owner;
    if (m_state->world != &a_world || m_state->isBusy)
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.shutdown.lifecycle"});
    ScopedFlag busy(m_state->isBusy);
    m_state->isRunning = false;
    std::optional<Error> failure;
    for (auto iterator = m_state->records.rbegin(); iterator != m_state->records.rend(); ++iterator)
    {
        auto released = m_state->release(*iterator, a_world);
        if (!released.has_value() && !failure)
            failure = *released.try_error();
    }
    m_state->records.clear();
    m_state->assetScopes.clear();
    return failure ? Result<void>::failure(*failure) : Result<void>::success();
}
Result<void> ScriptSystem::set_property(World &a_world, EntityHandle a_entity, std::string_view a_instanceId,
                                        const ScriptPropertyValue &a_value)
{
    auto owner = m_state->module->check_owner();
    if (!owner.has_value())
        return owner;
    if (m_state->world != &a_world || !m_state->isRunning || m_state->isBusy)
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.property.lifecycle"});
    ScopedFlag busy(m_state->isBusy);
    auto component = a_world.get_component<ScriptComponent>(a_entity);
    if (!component.has_value())
        return Result<void>::failure(*component.try_error());
    auto scripts = (*component.try_value())->scripts();
    auto target = std::find_if(scripts.begin(), scripts.end(),
                               [&](const auto &a_script) { return a_script.instanceId == a_instanceId; });
    if (target == scripts.end())
        return Result<void>::failure({ErrorCategory::InvalidArgument, "ScriptSystem.property.instance_missing"});
    const auto *type = m_state->find_type(target->typeId);
    if (!type)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.type_missing:" + target->typeId});
    }
    auto edited = apply_script_property_edit(*target, *type, a_value);
    if (!edited.has_value())
    {
        return edited;
    }
    auto resolved = m_state->resolve(*target);
    if (!resolved.has_value())
        return Result<void>::failure(*resolved.try_error());
    // 受理済み設定だけを公開し、次の reconcile が同じ Setter を重複実行しないよう更新する
    const auto record =
        std::find_if(m_state->records.begin(), m_state->records.end(), [&](const auto &a_record)
                     { return a_record.entity == a_entity && a_record.descriptor.instanceId == a_instanceId; });
    if (record == m_state->records.end())
        return Result<void>::failure({ErrorCategory::InvalidState, "ScriptSystem.property.not_instantiated"});
    const auto &api = m_state->module->api();
    auto changed =
        checked(api.set_property(api.context, record->token, text(a_value.propertyId), property_value(a_value)));
    if (!changed.has_value())
        return changed;
    auto stored = (*component.try_value())->set_scripts(std::move(scripts));
    if (!stored.has_value())
        return stored;
    record->descriptor = resolved.take_value();
    return Result<void>::success();
}

Result<void> attach_scene_scripts(const Scene &a_scene, World &a_world, SceneInstanceHandle a_instance)
{
    for (const auto &object : a_scene.descriptor().objects)
    {
        if (object.scripts.empty())
            continue;
        auto entity = a_world.find_by_id(a_instance, object.objectId);
        if (!entity.has_value())
            return Result<void>::failure(*entity.try_error());
        auto component = a_world.add_component<ScriptComponent>(*entity.try_value());
        if (!component.has_value())
            return Result<void>::failure(*component.try_error());
        auto set = (*component.try_value())->set_scripts(object.scripts);
        if (!set.has_value())
            return set;
    }
    return Result<void>::success();
}
} // namespace cue

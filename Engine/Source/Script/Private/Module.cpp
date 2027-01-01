#include <Script/Module.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <CueRuntime/ManagedPageQueue.h>

namespace cue
{
std::string detail::script_property_label(std::string_view a_id, std::string a_label)
{
    if (!a_label.empty())
    {
        return a_label;
    }
    // 保存 ID は ASCII の識別子。camelCase を分けて語頭だけを大文字へ変える
    a_label.reserve(a_id.size());
    char previous = ' ';
    for (const char character : a_id)
    {
        if (character == '_' || character == '-')
        {
            previous = ' ';
            continue;
        }
        const bool isUpper = character >= 'A' && character <= 'Z';
        const bool wasLowerOrDigit = (previous >= 'a' && previous <= 'z') || (previous >= '0' && previous <= '9');
        const bool startsWord = previous == ' ' || (isUpper && wasLowerOrDigit);
        if (startsWord && !a_label.empty())
        {
            a_label.push_back(' ');
        }
        const bool isLower = character >= 'a' && character <= 'z';
        a_label.push_back(startsWord && isLower ? static_cast<char>(character - 'a' + 'A') : character);
        previous = character;
    }
    return a_label;
}

namespace
{
/// @brief 外部入力に使う固定長 Error を確保なしで作る
CueScriptStatus invalid_status(const char *a_message) noexcept
{
    CueScriptStatus status{};
    status.code = 1;
    for (std::size_t index = 0; a_message[index] && index + 1 < sizeof(status.message); ++index)
        status.message[index] = a_message[index];
    return status;
}
/// @brief Module 所有文字列を次の Unload まで借用する
CueScriptString borrow(const std::string &a_text) noexcept
{
    return {a_text.data(), static_cast<std::uint32_t>(a_text.size())};
}
/// @brief Callback 中だけ使う Engine の公開 Table を検証する
bool valid_engine(const CueScriptEngineApi *a_api) noexcept
{
    return a_api && a_api->abiVersion == CUE_SCRIPT_ABI_VERSION && a_api->structSize == sizeof(CueScriptEngineApi) &&
           a_api->is_alive && a_api->get_transform && a_api->set_transform && a_api->find_by_name && a_api->report &&
           a_api->get_camera && a_api->get_mesh_renderer && a_api->find_script && a_api->get_scene_instance &&
           a_api->change_transform;
}
} // namespace

struct ScriptModule::State final
{
    struct Instance final
    {
        std::uint32_t typeIndex = 0;
        std::unique_ptr<Behaviour> behaviour;
        bool hasStarted = false;
        bool hasEnteredEnable = false;
        bool hasStopped = false;
        bool hasFailed = false;
    };

    std::vector<ScriptRegistration> registrations;
    ScriptPropertyValue lastRead;
    ManagedPageQueue managedPages;
    std::unordered_map<CueScriptInstance, Instance> instances;
    CueScriptInstance nextInstance = 1;
    std::size_t callDepth = 0;
    GameObject::ScriptAccess access{this, &callDepth, find_script};

    /// @brief C ABI の Token だけを受け取り、型と実体を同じ Game Module 内で照合する
    static Result<Behaviour *> find_script(void *a_context, const GameObject &a_object,
                                           const std::type_info &a_type, std::string_view a_instanceId)
    {
        auto &state = *static_cast<State *>(a_context);
        const ScriptRegistration *registration = nullptr;
        for (const auto &candidate : state.registrations)
        {
            if (candidate.type && *candidate.type == a_type)
            {
                if (registration)
                {
                    return Result<Behaviour *>::failure({ErrorCategory::InvalidArgument, "Script.lookup.type_ambiguous"});
                }
                registration = &candidate;
            }
        }
        if (!registration || a_instanceId.size() > 36)
        {
            return Result<Behaviour *>::failure({ErrorCategory::InvalidArgument, "Script.lookup.type_or_instance"});
        }
        const auto &api = a_object.m_api;
        CueScriptInstance token = 0;
        const CueScriptString instance{a_instanceId.data(), static_cast<std::uint32_t>(a_instanceId.size())};
        auto result = script_result(api.find_script(api.context, a_object.handle(),
                                                    borrow(registration->descriptor.typeId), instance, &token));
        if (!result.has_value())
        {
            return Result<Behaviour *>::failure(*result.try_error());
        }
        const auto found = state.instances.find(token);
        if (found == state.instances.end() || !found->second.hasStarted || found->second.hasStopped ||
            found->second.hasFailed || &state.registrations[found->second.typeIndex] != registration)
        {
            return Result<Behaviour *>::failure({ErrorCategory::InvalidState, "Script.lookup.instance"});
        }
        return Result<Behaviour *>::success(found->second.behaviour.get());
    }

    /// @brief 無効化、停止、失敗した Script への通知と新規購読を止める
    static void mute_subscriptions(Behaviour &a_behaviour) noexcept
    {
        a_behaviour.m_acceptsSubscriptions = false;
        a_behaviour.m_isActive = false;
    }

    /// @brief 停止・失敗時は既存の全購読を解放する
    static void clear_subscriptions(Behaviour &a_behaviour) noexcept
    {
        mute_subscriptions(a_behaviour);
        a_behaviour.m_eventSubscriptions.clear();
    }

    /// @brief 診断を上書きせず、失敗した Script の非同期要求と購読を停止する
    static void fail_callback(Instance &a_instance, const GameObject *a_object) noexcept
    {
        a_instance.hasFailed = true;
        clear_subscriptions(*a_instance.behaviour);
        if (a_object)
        {
            try
            {
                (void)a_instance.behaviour->m_asyncRequests.close(*a_object);
            }
            catch (...)
            {
                // 最初の Script 例外を ABI の診断として返す
            }
        }
    }

    /// @brief ゲーム Callback の失敗を終端として記録し、停止以外の再実行を抑止する
    template <typename Callback>
    static CueScriptStatus invoke(Instance &a_instance, Callback &&a_callback,
                                  const GameObject *a_object = nullptr) noexcept
    {
        try
        {
            auto result = a_callback();
            if (result.has_value())
                return {};
            fail_callback(a_instance, a_object);
            return script_status(*result.try_error());
        }
        catch (const Error &a_error)
        {
            fail_callback(a_instance, a_object);
            return script_status(a_error);
        }
        catch (...)
        {
            fail_callback(a_instance, a_object);
            return script_exception_status();
        }
    }

    /// @brief 登録数を返す。登録は公開後に変化しない
    static std::uint32_t CUE_SCRIPT_CALL type_count(void *a_context) noexcept
    {
        return a_context ? static_cast<std::uint32_t>(static_cast<State *>(a_context)->registrations.size()) : 0;
    }
    /// @brief 文字列は Module 所有値を借用し、Engine は Unload 前に複写する
    static CueScriptStatus CUE_SCRIPT_CALL type_info(void *a_context, std::uint32_t a_index,
                                                     CueScriptTypeInfo *a_info) noexcept
    {
        if (!a_context || !a_info)
            return invalid_status("Script.type_info.arguments");
        auto &state = *static_cast<State *>(a_context);
        if (a_index >= state.registrations.size())
            return invalid_status("Script.type_info.index");
        const auto &type = state.registrations[a_index].descriptor;
        *a_info = {borrow(type.typeId), borrow(type.displayName), type.schemaVersion,
                   static_cast<std::uint32_t>(type.properties.size())};
        return {};
    }
    /// @brief 登録済みの Property 情報だけを公開する
    static CueScriptStatus CUE_SCRIPT_CALL property_info(void *a_context, std::uint32_t a_type, std::uint32_t a_index,
                                                         CueScriptPropertyInfo *a_info) noexcept
    {
        if (!a_context || !a_info)
            return invalid_status("Script.property_info.arguments");
        auto &state = *static_cast<State *>(a_context);
        if (a_type >= state.registrations.size() || a_index >= state.registrations[a_type].descriptor.properties.size())
            return invalid_status("Script.property_info.index");
        const auto &property = state.registrations[a_type].descriptor.properties[a_index];
        *a_info = {borrow(property.propertyId), borrow(property.displayName),
                   {static_cast<std::uint32_t>(property.kind), property.defaultNumber, property.defaultBoolean ? 1u : 0u},
                   property.access.isEditable ? 1u : 0u, property.access.isPersistent ? 1u : 0u,
                   {borrow(property.defaultText), {}}, static_cast<std::uint32_t>(property.options.size()),
                   static_cast<std::uint32_t>(property.assetKind),
                   property.range.minimum, property.range.maximum, property.range.isInteger ? 1u : 0u,
                   property.presentation.isHidden ? 1u : 0u, property.presentation.elementIndex,
                   property.presentation.elementCount, borrow(property.presentation.heading),
                   borrow(property.presentation.description), borrow(property.presentation.previousId)};
        std::copy(property.defaultVector.begin(), property.defaultVector.end(), a_info->data.vector);
        return {};
    }

    /// @brief Enum の表示名と ID を不変の Module Metadata から借用する
    static CueScriptStatus CUE_SCRIPT_CALL property_option(void *a_context, std::uint32_t a_type,
                                                           std::uint32_t a_property, std::uint32_t a_option,
                                                           CueScriptPropertyOption *a_value) noexcept
    {
        if (!a_context || !a_value)
        {
            return invalid_status("Script.property_option.arguments");
        }
        const auto &registrations = static_cast<State *>(a_context)->registrations;
        if (a_type >= registrations.size() || a_property >= registrations[a_type].descriptor.properties.size())
        {
            return invalid_status("Script.property_option.property");
        }
        const auto &options = registrations[a_type].descriptor.properties[a_property].options;
        if (a_option >= options.size())
        {
            return invalid_status("Script.property_option.index");
        }
        *a_value = {borrow(options[a_option].id), borrow(options[a_option].displayName)};
        return {};
    }

    /// @brief 破棄前の保存可能な値を読み、文字列を次の読み取りまで Module 側で保持する
    static CueScriptStatus CUE_SCRIPT_CALL read_property(void *a_context, CueScriptInstance a_token,
                                                         std::uint32_t a_index, CueScriptPropertyValue *a_output,
                                                         CueScriptPropertyData *a_data) noexcept
    {
        try
        {
            if (!a_context || !a_output || !a_data)
                return invalid_status("Script.read_property.context");
            auto &state = *static_cast<State *>(a_context);
            const auto found = state.instances.find(a_token);
            if (found == state.instances.end() || found->second.hasStopped)
                return invalid_status("Script.read_property.instance");
            const auto &registration = state.registrations[found->second.typeIndex];
            if (a_index >= registration.getters.size() || a_index >= registration.descriptor.properties.size() ||
                !registration.getters[a_index])
                return invalid_status("Script.read_property.unavailable");
            const auto &property = registration.descriptor.properties[a_index];
            auto &value = state.lastRead;
            value = property.default_value();
            registration.getters[a_index](*found->second.behaviour, value);
            if (!script_property_accepts(property, value))
                return invalid_status("Script.read_property.invalid_value");
            *a_output = {static_cast<std::uint32_t>(value.kind), value.number, value.boolean ? 1u : 0u};
            a_data->text = borrow(value.text);
            std::copy(value.vector.begin(), value.vector.end(), a_data->vector);
            return {};
        }
        catch (...)
        {
            return script_exception_status();
        }
    }

    /// @brief ID と型を検証した後だけ SDK の Setter を実行する
    static CueScriptStatus assign(State &a_state, Instance &a_instance, const ScriptPropertyValue &a_value)
    {
        if (a_instance.hasStopped || a_instance.hasFailed)
        {
            return invalid_status("Script.set_property.arguments");
        }
        const auto &registration = a_state.registrations[a_instance.typeIndex];
        const auto &properties = registration.descriptor.properties;
        const auto found = std::find_if(properties.begin(), properties.end(),
            [&](const auto &a_property) { return a_property.propertyId == a_value.propertyId; });
        if (found != properties.end() && found->kind == ScriptPropertyKind::Number && a_value.kind == found->kind)
        {
            const auto &range = found->range;
            if (!range.contains(a_value.number))
            {
                // invoke に入る前なら Instance の変更も失敗記録もなく同じ Play で再入力できる
                CueScriptStatus rejected{};
                rejected.code = CUE_SCRIPT_PROPERTY_RANGE_REJECTED;
                std::snprintf(rejected.message, sizeof(rejected.message), "%s = %.17g is outside %s[%.17g, %.17g]",
                              found->propertyId.c_str(), a_value.number, range.isInteger ? "integers " : "",
                              range.minimum, range.maximum);
                return rejected;
            }
        }
        if (found == properties.end() || !script_property_accepts(*found, a_value))
        {
            return invalid_status("Script.set_property.schema");
        }
        const auto index = static_cast<std::size_t>(found - properties.begin());
        return invoke(a_instance,
                      [&]()
                      {
                          if (!registration.setters.empty())
                          {
                              return registration.setters[index](*a_instance.behaviour, a_value);
                          }
                          return a_instance.behaviour->set_property(a_value.propertyId, a_value);
                      });
    }
    /// @brief Script ごとの確保量は維持し、1 更新の返却枠だけを同じ Module の全 Instance で共有する
    static void CUE_SCRIPT_CALL begin_update(void *a_context, std::uint32_t a_pageLimit) noexcept
    {
        // 大量の解放に時間がかかる環境でも、残りを次の更新に回す
        constexpr auto k_timeLimit = std::chrono::microseconds{1000};
        static_cast<State *>(a_context)->managedPages.begin_update(a_pageLimit, k_timeLimit);
    }

    /// @brief Factory と既定値の適用が全て成功してから Token を公開する
    static CueScriptStatus CUE_SCRIPT_CALL create(void *a_context, std::uint32_t a_type,
                                                  CueScriptInstance *a_token) noexcept
    {
        try
        {
            if (!a_context || !a_token)
                return invalid_status("Script.create.arguments");
            auto &state = *static_cast<State *>(a_context);
            if (a_type >= state.registrations.size() ||
                state.nextInstance == (std::numeric_limits<CueScriptInstance>::max)())
                return invalid_status("Script.create.type_or_capacity");
            Instance instance{a_type, state.registrations[a_type].create()};
            if (!instance.behaviour)
                return invalid_status("Script.create.null_instance");
            instance.behaviour->m_managedPages = &state.managedPages;
            for (const auto &property : state.registrations[a_type].descriptor.properties)
            {
                auto assigned = assign(state, instance, property.default_value());
                if (assigned.code)
                    return assigned;
            }
            const auto token = state.nextInstance++;
            instance.behaviour->m_instanceToken = token;
            state.instances.emplace(token, std::move(instance));
            *a_token = token;
            return {};
        }
        catch (...)
        {
            return script_exception_status();
        }
    }
    /// @brief 未生成・破棄済み Token を拒否し、Module の外へ例外を漏らさない
    static CueScriptStatus CUE_SCRIPT_CALL set_property(void *a_context, CueScriptInstance a_token,
                                                        CueScriptString a_id, CueScriptPropertyValue a_value) noexcept
    {
        try
        {
            const auto kind = static_cast<ScriptPropertyKind>(a_value.kind);
            if (!a_context || !a_id.data || !a_id.size || a_id.size > 128 ||
                (kind != ScriptPropertyKind::Number && kind != ScriptPropertyKind::Boolean) || a_value.boolean > 1)
            {
                return invalid_status("Script.set_property.context");
            }
            auto &state = *static_cast<State *>(a_context);
            const auto found = state.instances.find(a_token);
            if (found == state.instances.end())
                return invalid_status("Script.set_property.instance");
            return assign(state, found->second,
                          {std::string(a_id.data, a_id.size), kind, a_value.number, a_value.boolean != 0});
        }
        catch (...)
        {
            return script_exception_status();
        }
    }

    /// @brief 借用された ABI 9 の追加値を検証し、Module が所有する値として Setter へ渡す
    static CueScriptStatus CUE_SCRIPT_CALL set_extended_property(void *a_context, CueScriptInstance a_token,
                                                                CueScriptString a_id, std::uint32_t a_kind,
                                                                const CueScriptPropertyData *a_value) noexcept
    {
        try
        {
            const auto kind = static_cast<ScriptPropertyKind>(a_kind);
            if (!a_context || !a_id.data || !a_id.size || a_id.size > 128 || !a_value ||
                kind == ScriptPropertyKind::Number || kind == ScriptPropertyKind::Boolean ||
                a_value->text.size > k_maxScriptPropertyTextBytes || (a_value->text.size && !a_value->text.data))
            {
                return invalid_status("Script.set_extended_property.arguments");
            }
            auto &state = *static_cast<State *>(a_context);
            const auto found = state.instances.find(a_token);
            if (found == state.instances.end())
            {
                return invalid_status("Script.set_property.instance");
            }
            ScriptPropertyValue value{std::string(a_id.data, a_id.size), kind};
            if (a_value->text.size)
            {
                value.text.assign(a_value->text.data, a_value->text.size);
            }
            std::copy_n(a_value->vector, value.vector.size(), value.vector.begin());
            return assign(state, found->second, value);
        }
        catch (...)
        {
            return script_exception_status();
        }
    }
    /// @brief 開始前に状態を記録し、例外や Result 失敗でも stop を許可する
    static CueScriptStatus CUE_SCRIPT_CALL start(void *a_context, CueScriptInstance a_token,
                                                 const CueScriptEngineApi *a_api, CueScriptEntity a_entity) noexcept
    {
        try
        {
            if (!a_context || !valid_engine(a_api))
                return invalid_status("Script.start.arguments");
            auto &state = *static_cast<State *>(a_context);
            auto found = state.instances.find(a_token);
            if (found == state.instances.end() || found->second.hasStarted || found->second.hasStopped ||
                found->second.hasFailed)
                return invalid_status("Script.start.lifecycle");
            found->second.hasStarted = true;
            found->second.behaviour->m_acceptsSubscriptions = true;
            GameObject object(*a_api, a_entity, &state.access);
            return invoke(found->second, [&]()
            {
                auto &script = *found->second.behaviour;
                GameObject::CallbackScope callback(script, object, {});
                script.awake();
                script.start();
                // void の入口でも暗黙 Transform 操作の失敗を ABI の Status へ伝える
                return callback.finish(Result<void>::success());
            }, &object);
        }
        catch (...)
        {
            return script_exception_status();
        }
    }
    /// @brief 開始済みの Instance だけを直列更新する
    static CueScriptStatus CUE_SCRIPT_CALL update(void *a_context, CueScriptInstance a_token,
                                                  const CueScriptEngineApi *a_api, CueScriptEntity a_entity,
                                                  CueScriptUpdateContext a_update) noexcept
    {
        try
        {
            if (!a_context || !valid_engine(a_api) || a_update.deltaNanoseconds < 0)
                return invalid_status("Script.update.arguments");
            auto &state = *static_cast<State *>(a_context);
            auto found = state.instances.find(a_token);
            if (found == state.instances.end() || !found->second.hasStarted || found->second.hasStopped ||
                found->second.hasFailed)
                return invalid_status("Script.update.lifecycle");
            GameObject object(*a_api, a_entity, &state.access);
            const GameObject::UpdateContext context{std::chrono::nanoseconds(a_update.deltaNanoseconds), a_update.tick};
            return invoke(found->second, [&]()
            {
                auto &script = *found->second.behaviour;
                GameObject::CallbackScope callback(script, object, context);
                if (script.m_asyncRequests.update(object))
                {
                    script.update();
                }
                // 正常復帰だけでは成功とせず、Callback が記録した最初の失敗も回収する
                return callback.finish(Result<void>::success());
            }, &object);
        }
        catch (...)
        {
            return script_exception_status();
        }
    }
    /// @brief 生成された型の実行対象を一度だけ読み取る
    static CueScriptStatus CUE_SCRIPT_CALL callback_mask(void *a_context, CueScriptInstance a_token,
                                                         std::uint32_t *a_mask) noexcept
    {
        if (!a_context || !a_mask)
        {
            return invalid_status("Script.callback_mask.arguments");
        }
        const auto &instances = static_cast<State *>(a_context)->instances;
        const auto found = instances.find(a_token);
        if (found == instances.end())
        {
            return invalid_status("Script.callback_mask.instance");
        }
        *a_mask = found->second.behaviour->callback_mask();
        return {};
    }

    /// @brief 有効化済みの Instance に通常更新と同じ例外境界、Tick、Entity を渡す
    static CueScriptStatus CUE_SCRIPT_CALL phase(void *a_context, CueScriptInstance a_token,
                                                 const CueScriptEngineApi *a_api, CueScriptEntity a_entity,
                                                 CueScriptUpdateContext a_update, std::uint32_t a_phase,
                                                 std::uint32_t a_value) noexcept
    {
        if (!a_context || !valid_engine(a_api) || a_update.deltaNanoseconds < 0 || a_value > 1)
        {
            return invalid_status("Script.phase.arguments");
        }
        auto &state = *static_cast<State *>(a_context);
        const auto found = state.instances.find(a_token);
        if (found == state.instances.end() || !found->second.hasEnteredEnable || found->second.hasStopped ||
            found->second.hasFailed)
        {
            return invalid_status("Script.phase.lifecycle");
        }
        const GameObject object(*a_api, a_entity, &state.access);
        const GameObject::UpdateContext context{std::chrono::nanoseconds(a_update.deltaNanoseconds), a_update.tick};
        return invoke(found->second, [&]()
        {
            auto &script = *found->second.behaviour;
            GameObject::CallbackScope callback(script, object, context);
            switch (a_phase)
            {
            case CUE_SCRIPT_FIXED_UPDATE:
                script.fixed_update();
                break;
            case CUE_SCRIPT_LATE_UPDATE:
                script.late_update();
                break;
            case CUE_SCRIPT_APPLICATION_FOCUS:
                script.on_application_focus(a_value != 0);
                break;
            case CUE_SCRIPT_APPLICATION_PAUSE:
                script.on_application_pause(a_value != 0);
                break;
            default:
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Script.phase.kind"});
            }
            return callback.finish(Result<void>::success());
        }, &object);
    }

    /// @brief 通常 Update と同じ Script 実行境界で Animation のイベントを受け取る
    static CueScriptStatus CUE_SCRIPT_CALL animation_event(void *a_context, CueScriptInstance a_token,
                                                           const CueScriptEngineApi *a_api, CueScriptEntity a_entity,
                                                           CueScriptUpdateContext a_update, std::uint32_t a_clip,
                                                           std::uint32_t a_eventId) noexcept
    {
        if (a_eventId == 0)
        {
            return invalid_status("Script.animation_event.arguments");
        }
        return playback_event(a_context, a_token, a_api, a_entity, a_update,
                              [&](Behaviour &a_script) { a_script.on_animation_event(a_clip, a_eventId); });
    }

    /// @brief 再生通知の型は境界で検証し、ゲームコードには列挙値として渡す
    static CueScriptStatus CUE_SCRIPT_CALL effect_event(void *a_context, CueScriptInstance a_token,
                                                        const CueScriptEngineApi *a_api, CueScriptEntity a_entity,
                                                        CueScriptUpdateContext a_update,
                                                        std::uint32_t a_reason) noexcept
    {
        if (a_reason == 0 || a_reason > static_cast<std::uint32_t>(EffectEvent::Restarted))
        {
            return invalid_status("Script.effect_event.arguments");
        }
        return playback_event(a_context, a_token, a_api, a_entity, a_update, [&](Behaviour &a_script)
                              { a_script.on_effect_event(static_cast<EffectEvent>(a_reason)); });
    }

    /// @brief Game Module 内の例外境界で文字列を所有値に変換し、次の通知で失効させない
    static CueScriptStatus CUE_SCRIPT_CALL timeline_event(void *a_context, CueScriptInstance a_token,
                                                          const CueScriptEngineApi *a_api, CueScriptEntity a_entity,
                                                          CueScriptUpdateContext a_update,
                                                          const CueScriptTimelineEvent *a_event) noexcept
    {
        if (!a_event || !a_event->timelineId.data || !a_event->eventId.data || !a_event->trackId.data ||
            !a_event->name.data || (a_event->targetId.size && !a_event->targetId.data) ||
            !std::isfinite(a_event->position) || a_event->position < 0 || a_event->action < 0 ||
            a_event->action > static_cast<std::int32_t>(ScriptTimelineAction::Restore) || a_event->kind < 0 ||
            a_event->kind > static_cast<std::int32_t>(ScriptTimelineKind::Effect))
        {
            return invalid_status("Script.timeline_event.arguments");
        }
        return playback_event(a_context, a_token, a_api, a_entity, a_update,
                              [&](Behaviour &a_script)
                              {
                                  const auto copy = [](CueScriptString a_string)
                                  { return a_string.size ? std::string(a_string.data, a_string.size) : std::string{}; };
                                  a_script.on_timeline_event({copy(a_event->timelineId), copy(a_event->eventId),
                                                              copy(a_event->trackId), copy(a_event->targetId),
                                                              copy(a_event->name), a_event->position,
                                                              static_cast<ScriptTimelineAction>(a_event->action),
                                                              static_cast<ScriptTimelineKind>(a_event->kind)});
                              });
    }

    /// @brief Animation、Effect、Timeline の通知に同じ有効期間・例外境界を適用する
    template <class Notify>
    static CueScriptStatus playback_event(void *a_context, CueScriptInstance a_token, const CueScriptEngineApi *a_api,
                                          CueScriptEntity a_entity, CueScriptUpdateContext a_update,
                                          Notify &&a_notify) noexcept
    {
        if (!a_context || !valid_engine(a_api) || a_update.deltaNanoseconds < 0)
        {
            return invalid_status("Script.playback_event.arguments");
        }
        auto &state = *static_cast<State *>(a_context);
        const auto found = state.instances.find(a_token);
        if (found == state.instances.end() || !found->second.hasStarted || !found->second.hasEnteredEnable ||
            found->second.hasStopped || found->second.hasFailed)
        {
            return invalid_status("Script.playback_event.lifecycle");
        }
        const GameObject object(*a_api, a_entity, &state.access);
        const GameObject::UpdateContext context{std::chrono::nanoseconds(a_update.deltaNanoseconds), a_update.tick};
        return invoke(
            found->second,
            [&]()
            {
                auto &script = *found->second.behaviour;
                GameObject::CallbackScope callback(script, object, context);
                a_notify(script);
                return callback.finish(Result<void>::success());
            },
            &object);
    }

    /// @brief 物理更新を終えた有効な Instance へ接触結果を配送する
    static CueScriptStatus CUE_SCRIPT_CALL collision(void *a_context, CueScriptInstance a_token,
                                                     const CueScriptEngineApi *a_api, CueScriptEntity a_entity,
                                                     CueScriptUpdateContext a_update,
                                                     CueScriptCollisionEvent a_collision) noexcept
    {
        if (!a_context || !valid_engine(a_api) || a_update.deltaNanoseconds < 0 ||
            a_collision.phase > CUE_SCRIPT_COLLISION_EXIT || a_collision.isTrigger > 1u)
        {
            return invalid_status("Script.collision.arguments");
        }
        auto &state = *static_cast<State *>(a_context);
        const auto found = state.instances.find(a_token);
        if (found == state.instances.end() || !found->second.hasStarted || !found->second.hasEnteredEnable ||
            found->second.hasStopped || found->second.hasFailed)
        {
            return invalid_status("Script.collision.lifecycle");
        }
        const GameObject object(*a_api, a_entity, &state.access);
        const GameObject::UpdateContext context{std::chrono::nanoseconds(a_update.deltaNanoseconds), a_update.tick};
        return invoke(found->second, [&]()
        {
            auto &script = *found->second.behaviour;
            GameObject::CallbackScope callback(script, object, context);
            const ScriptCollision result{
                GameObjectRef(Result<GameObject>::success(GameObject(*a_api, a_collision.other, &state.access))),
                a_collision.isTrigger != 0u};
            switch (a_collision.phase)
            {
            case CUE_SCRIPT_COLLISION_ENTER:
                result.isTrigger ? script.OnTriggerEnter(result) : script.OnCollisionEnter(result);
                break;
            case CUE_SCRIPT_COLLISION_STAY:
                result.isTrigger ? script.OnTriggerStay(result) : script.OnCollisionStay(result);
                break;
            case CUE_SCRIPT_COLLISION_EXIT:
                result.isTrigger ? script.OnTriggerExit(result) : script.OnCollisionExit(result);
                break;
            }
            return callback.finish(Result<void>::success());
        }, &object);
    }
    /// @brief 開始が失敗した場合も一度だけ停止する。後始末の失敗で再呼出しをしない
    static CueScriptStatus CUE_SCRIPT_CALL stop(void *a_context, CueScriptInstance a_token,
                                                const CueScriptEngineApi *a_api, CueScriptEntity a_entity) noexcept
    {
        try
        {
            if (!a_context || !valid_engine(a_api))
                return invalid_status("Script.stop.arguments");
            auto &state = *static_cast<State *>(a_context);
            auto found = state.instances.find(a_token);
            if (found == state.instances.end())
                return invalid_status("Script.stop.instance");
            if (!found->second.hasStarted || found->second.hasStopped)
                return {};
            found->second.hasStopped = true;
            clear_subscriptions(*found->second.behaviour);
            GameObject object(*a_api, a_entity, &state.access);
            return invoke(found->second, [&]()
            {
                auto &script = *found->second.behaviour;
                GameObject::CallbackScope callback(script, object, {});
                auto released = script.m_asyncRequests.close(object);
                auto stopped = script.stop(object);
                script.on_destroy();
                return callback.finish(stopped.has_value() ? std::move(released) : std::move(stopped));
            }, &object);
        }
        catch (...)
        {
            return script_exception_status();
        }
    }
    /// @brief Instance は生成した Module の Allocator で破棄し、Token は再利用しない
    static CueScriptStatus CUE_SCRIPT_CALL destroy(void *a_context, CueScriptInstance a_token) noexcept
    {
        try
        {
            if (!a_context)
                return invalid_status("Script.destroy.context");
            auto &state = *static_cast<State *>(a_context);
            auto found = state.instances.find(a_token);
            if (found == state.instances.end())
                return invalid_status("Script.destroy.instance");
            if (found->second.hasStarted && !found->second.hasStopped)
                return invalid_status("Script.destroy.running");
            state.instances.erase(found);
            return {};
        }
        catch (...)
        {
            return script_exception_status();
        }
    }

    /// @brief 旧 ABI の有効状態だけを更新し、既存の購読と Lifecycle 入口には触れない
    static CueScriptStatus CUE_SCRIPT_CALL set_active(void *a_context, CueScriptInstance a_token,
                                                       std::uint32_t a_active) noexcept
    {
        if (!a_context || a_active > 1)
        {
            return invalid_status("Script.set_active.arguments");
        }
        auto &state = *static_cast<State *>(a_context);
        const auto found = state.instances.find(a_token);
        if (found == state.instances.end() || found->second.hasStopped || found->second.hasFailed)
        {
            return invalid_status("Script.set_active.instance");
        }
        found->second.behaviour->m_isActive = a_active != 0;
        return {};
    }

    /// @brief 開始済み Instance を有効にし、Context を借用して on_enable を一度呼ぶ
    static CueScriptStatus CUE_SCRIPT_CALL enable(void *a_context, CueScriptInstance a_token,
                                                   const CueScriptEngineApi *a_api, CueScriptEntity a_entity) noexcept
    {
        if (!a_context || !valid_engine(a_api))
        {
            return invalid_status("Script.enable.arguments");
        }
        auto &state = *static_cast<State *>(a_context);
        const auto found = state.instances.find(a_token);
        if (found == state.instances.end() || !found->second.hasStarted || found->second.hasStopped ||
            found->second.hasFailed)
        {
            return invalid_status("Script.enable.lifecycle");
        }
        auto &instance = found->second;
        if (instance.hasEnteredEnable)
        {
            return {};
        }
        // 途中で失敗した状態も on_disable で後始末できるよう、Callback の前に記録する
        instance.hasEnteredEnable = true;
        auto &script = *instance.behaviour;
        script.m_isActive = true;
        script.m_acceptsSubscriptions = true;
        script.m_isRegisteringForActivation = true;
        script.m_asyncRequests.reopen();
        const GameObject object(*a_api, a_entity, &state.access);
        const auto status = invoke(instance, [&]()
        {
            GameObject::CallbackScope callback(script, object, {});
            script.on_enable();
            return callback.finish(Result<void>::success());
        }, &object);
        script.m_isRegisteringForActivation = false;
        return status;
    }

    /// @brief 通知を先に停止し、有効化に入った Instance の後始末を一度だけ実行する
    static CueScriptStatus CUE_SCRIPT_CALL disable(void *a_context, CueScriptInstance a_token,
                                                    const CueScriptEngineApi *a_api, CueScriptEntity a_entity) noexcept
    {
        if (!a_context || !valid_engine(a_api))
        {
            return invalid_status("Script.disable.arguments");
        }
        auto &state = *static_cast<State *>(a_context);
        const auto found = state.instances.find(a_token);
        if (found == state.instances.end() || !found->second.hasStarted || found->second.hasStopped)
        {
            return invalid_status("Script.disable.lifecycle");
        }
        auto &instance = found->second;
        auto &script = *instance.behaviour;
        mute_subscriptions(script);
        // start や update で登録した購読は再有効化で再開し、on_enable の購読だけ取り除く
        std::erase_if(script.m_eventSubscriptions, [](const auto &a_subscription)
        {
            if (!a_subscription->isActivationScoped)
            {
                return false;
            }
            a_subscription->isConnected = false;
            return true;
        });
        const bool shouldNotify = std::exchange(instance.hasEnteredEnable, false);
        const GameObject object(*a_api, a_entity, &state.access);
        return invoke(instance, [&]()
        {
            GameObject::CallbackScope callback(script, object, {});
            auto released = script.m_asyncRequests.close(object);
            if (shouldNotify)
            {
                script.on_disable();
            }
            return callback.finish(std::move(released));
        }, &object);
    }
};

ScriptModule::ScriptModule(CreateToken, std::unique_ptr<State> a_state) noexcept : m_state(std::move(a_state))
{
}

ScriptModule::~ScriptModule() = default;

Result<std::unique_ptr<ScriptModule>> ScriptModule::create(std::vector<ScriptRegistration> a_registrations)
{
    try
    {
        if (a_registrations.size() > k_maxScriptTypes)
            return Result<std::unique_ptr<ScriptModule>>::failure(
                {ErrorCategory::InvalidArgument, "ScriptModule.type_count"});
        std::unordered_set<std::string_view> typeIds;
        for (const auto &registration : a_registrations)
        {
            const auto &type = registration.descriptor;
            auto valid = validate_script_type(type);
            if (!valid.has_value())
                return Result<std::unique_ptr<ScriptModule>>::failure(*valid.try_error());
            if (!registration.create || !typeIds.insert(type.typeId).second)
                return Result<std::unique_ptr<ScriptModule>>::failure(
                    {ErrorCategory::InvalidArgument, "ScriptModule.type"});
            if (!registration.setters.empty() &&
                (registration.setters.size() != type.properties.size() ||
                 std::any_of(registration.setters.begin(), registration.setters.end(),
                             [](const auto &a_setter) { return !a_setter; })))
            {
                return Result<std::unique_ptr<ScriptModule>>::failure(
                    {ErrorCategory::InvalidArgument, "ScriptModule.property_bindings"});
            }
        }
        auto state = std::make_unique<State>();
        state->registrations = std::move(a_registrations);
        return Result<std::unique_ptr<ScriptModule>>::success(
            std::make_unique<ScriptModule>(CreateToken{}, std::move(state)));
    }
    catch (...)
    {
        return Result<std::unique_ptr<ScriptModule>>::failure({ErrorCategory::Fatal, "ScriptModule.create.exception"});
    }
}

CueScriptStatus ScriptModule::get_api(std::uint32_t a_version, CueScriptModuleApi &a_api) noexcept
{
    if (a_version != CUE_SCRIPT_ABI_VERSION)
        return invalid_status("ScriptModule.abi_version");
    a_api = {CUE_SCRIPT_ABI_VERSION,
             sizeof(CueScriptModuleApi),
             sizeof(void *),
             CUE_SCRIPT_CONFIGURATION,
             m_state.get(),
             State::type_count,
             State::type_info,
             State::property_info,
             State::create,
             State::set_property,
             State::start,
             State::update,
             State::stop,
             State::destroy,
             State::set_active,
             State::set_extended_property,
             State::property_option,
             State::enable,
             State::disable,
             State::collision,
             State::animation_event,
             State::begin_update,
             State::effect_event,
             State::callback_mask,
             State::phase,
             State::read_property,
             State::timeline_event};
    return {};
}
} // namespace cue

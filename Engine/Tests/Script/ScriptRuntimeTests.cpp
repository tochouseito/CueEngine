#include <ScriptRuntime/ScriptSystem.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <Assets/ModelAsset.h>
#include <CueRuntime/ManagedState.h>
#include <Jobs/JobSystem.h>
#include <Math/Quaternion.h>
#include <Math/VectorOperations.h>
#include <Foundation/CpuMemory.h>
#include <RenderData/AnimationController.h>
#include <Runtime/Components/CameraComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Prefab.h>
#include <Scene/Scene.h>
#include <SceneRuntime/PrefabInstantiation.h>
#include <SceneRuntime/RenderSceneExtraction.h>
#include <SceneRuntime/SceneInstantiation.h>
#include <Script/Module.h>
#include <Script/Require.h>
#include <Script/ScriptEvent.h>
#include <ScriptRuntime/ScriptJobs.h>

#if defined(_WIN32)
#include <Assets/ResourceManager.h>
#include <Platform/Windows/WindowsPlatform.h>
#endif

namespace
{
#define CUE_RUNTIME_SCRIPT_CHECK(...)                                                                                  \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Script Runtime check failed at %d: %s\n", __LINE__, #__VA_ARGS__);                   \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

constexpr const char *k_firstScriptId = "3ce1feb2-e711-4ca3-9698-2b32e0d9637c";
constexpr const char *k_secondScriptId = "684f8846-e5ba-45d9-90be-7cbf6f3810be";
constexpr const char *k_objectId = "9a00d731-7759-424c-9ade-fd086d624551";

// ABI 10 と 11 の Engine API はヘッダーと Context、35 個の関数ポインターを持つ
struct LegacyEngineApiLayout final
{
    std::uint32_t abiVersion;
    std::uint32_t structSize;
    void *context;
    decltype(CueScriptEngineApi::is_alive) functions[35];
};

static_assert(sizeof(LegacyEngineApiLayout) == offsetof(CueScriptEngineApi, get_active));

struct Counters final
{
    unsigned created = 0;
    unsigned destroyed = 0;
    unsigned started = 0;
    unsigned updated = 0;
    unsigned stopped = 0;
    unsigned setters = 0;
    unsigned stoppedDeadEntity = 0;
    unsigned failAtStart = 0;
    double lastStartedSpeed = 0.0;
    double lastUpdatedSpeed = 0.0;
    bool shouldThrowUpdate = false;
    bool shouldReport = false;
    std::vector<std::uint32_t> timelineRecipients;
};

// C の登録入口を持つ静的 Module Fixture。各 Test の World より長く所有する
Counters g_counters;
std::unique_ptr<cue::ScriptModule> g_module;
std::optional<std::uint32_t> g_configurationOverride;
std::uint32_t g_legacyAbi = 0;
unsigned g_legacyEnabled = 0;
unsigned g_legacyDisabled = 0;
unsigned g_legacySetActiveCalls = 0;
unsigned g_legacyFixedUpdates = 0;
std::uint32_t g_lastAbiRequest = 0;
unsigned g_abiRequests = 0;
bool g_checkedLegacyPrefix = false;

class Move final : public cue::Behaviour
{
  public:
    /// @brief Module Factory が実体を作った回数を数える
    Move()
    {
        ++g_counters.created;
    }
    /// @brief World 停止時に Module 内で実体が回収されたことを数える
    ~Move() override
    {
        ++g_counters.destroyed;
    }
    /// @brief 既定値と実行時変更の重複適用を検出する
    cue::Result<void> set_property(std::string_view a_id, const cue::ScriptPropertyValue &a_value) override
    {
        if (a_id != "speed")
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "Move.property"});
        ++g_counters.setters;
        m_speed = a_value.number;
        return cue::Result<void>::success();
    }
    /// @brief Active 化時の一度だけの開始と部分失敗を検証する
    void start() override
    {
        ++g_counters.started;
        g_counters.lastStartedSpeed = m_speed;
        if (m_hasStarted || delta_time_seconds() != 0.0f || update_tick() != 0)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Move.start.context"};
        }
        m_hasStarted = true;
        if (g_counters.started == g_counters.failAtStart)
        {
            throw cue::Error{cue::ErrorCategory::PlatformFailure, "Move.partial_start"};
        }
        auto object = self();
        if (const auto *error = object.try_error())
            throw *error;
        auto alive = object.try_value()->is_alive();
        if (!alive.has_value() || !*alive.try_value())
            throw cue::Error{cue::ErrorCategory::InvalidState, "Move.start.entity"};
        if (g_counters.shouldReport)
        {
            auto reported = object.try_value()->report(2, "fixture diagnostic");
            if (!reported.has_value())
                throw *reported.try_error();
        }
    }
    /// @brief ABI 経由の Transform 変更と終端例外を検証する
    void update() override
    {
        if (!m_hasStarted || update_tick() <= m_lastTick)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Move.update.order"};
        }
        m_lastTick = update_tick();
        ++g_counters.updated;
        g_counters.lastUpdatedSpeed = m_speed;
        if (g_counters.shouldThrowUpdate)
            throw std::runtime_error("Move.update fixture exception");
        auto value = transform.get();
        value.position.x +=
            static_cast<float>(m_speed * std::chrono::duration<double>(delta_time()).count());
        transform.set(value);
    }
    /// @brief 同一 Scene ファイルを複数回開いても通知先は発行元の実体に限る
    void on_timeline_event(const cue::ScriptTimelineEvent &a_event) override
    {
        if (a_event.action != cue::ScriptTimelineAction::Restore || a_event.kind != cue::ScriptTimelineKind::Effect ||
            a_event.name != "Flash" || update_tick() != m_lastTick)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Move.timeline.context"};
        }
        g_counters.timelineRecipients.push_back(game_object().handle().index);
    }
    /// @brief 削除済み Entity でも停止が一度だけ呼ばれることを数える
    cue::Result<void> stop(cue::GameObject &a_self) override
    {
        ++g_counters.stopped;
        auto alive = a_self.is_alive();
        if (alive.has_value() && !*alive.try_value())
            ++g_counters.stoppedDeadEntity;
        return cue::Result<void>::success();
    }

  private:
    double m_speed = 0;
    std::uint64_t m_lastTick = 0;
    bool m_hasStarted = false;
};

/// @brief 旧 Module と同様に、報告された Engine API の版と Table の大きさを厳密に照合する
CueScriptStatus CUE_SCRIPT_CALL legacy_start(void *, CueScriptInstance, const CueScriptEngineApi *a_api,
                                             CueScriptEntity) noexcept
{
    const auto expected =
        g_legacyAbi == CUE_SCRIPT_ABI_VERSION_40 ? sizeof(CueScriptEngineApi)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_39 ? offsetof(CueScriptEngineApi, timeline)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_38 ? offsetof(CueScriptEngineApi, prepare_pool)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_37 ? offsetof(CueScriptEngineApi, play_entity_sound)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_36 ? offsetof(CueScriptEngineApi, play_camera_shake)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_35 ? offsetof(CueScriptEngineApi, blend_main_camera)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_34 ? offsetof(CueScriptEngineApi, screen_point_to_ray)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_33 ? offsetof(CueScriptEngineApi, travel_spline)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_32 ? offsetof(CueScriptEngineApi, get_spline)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_31 ? offsetof(CueScriptEngineApi, set_material_parameter)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_30 ? offsetof(CueScriptEngineApi, draw_polygon)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_29 ? offsetof(CueScriptEngineApi, draw_ui)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_28
            ? offsetof(CueScriptEngineApi, report_instance) + sizeof(CueScriptEngineApi::report_instance)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_27 ? offsetof(CueScriptEngineApi, set_animation_parameter) +
                                                         sizeof(CueScriptEngineApi::set_animation_parameter)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_26
            ? offsetof(CueScriptEngineApi, visual_asset) + sizeof(CueScriptEngineApi::visual_asset)
        : g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_24 ? offsetof(CueScriptEngineApi, read_pointer)
        : g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_22 ? offsetof(CueScriptEngineApi, list_save_slots)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_21 ? offsetof(CueScriptEngineApi, control_effect)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_20 ? offsetof(CueScriptEngineApi, get_hardware_status)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_19 ? offsetof(CueScriptEngineApi, get_display_settings)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_18 ? offsetof(CueScriptEngineApi, set_animation_speed)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_17 ? offsetof(CueScriptEngineApi, raycast)
        : g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_16 ? offsetof(CueScriptEngineApi, play_sound)
        : g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_14 ? offsetof(CueScriptEngineApi, read_table_row_v2)
        : g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_12 ? offsetof(CueScriptEngineApi, read_table_row)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_2  ? offsetof(CueScriptEngineApi, change_transform)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_3  ? offsetof(CueScriptEngineApi, request_asset)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_4  ? offsetof(CueScriptEngineApi, set_base_color_texture)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_7  ? offsetof(CueScriptEngineApi, read_input)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_8  ? offsetof(CueScriptEngineApi, set_main_camera)
        : g_legacyAbi == CUE_SCRIPT_ABI_VERSION_9  ? offsetof(CueScriptEngineApi, read_input_action)
        : g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_10 ? sizeof(LegacyEngineApiLayout)
                                                   : offsetof(CueScriptEngineApi, prefetch_asset);
    g_checkedLegacyPrefix = a_api && a_api->abiVersion == g_legacyAbi && a_api->structSize == expected;
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_10)
    {
        // 旧 Module の末尾にある入力の読み取りと再割り当ても有効なままにする
        g_checkedLegacyPrefix = a_api->read_input_action && a_api->rebind_input_action;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_12)
    {
        g_checkedLegacyPrefix = a_api->get_active != nullptr;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_14)
    {
        g_checkedLegacyPrefix = a_api->read_table_row != nullptr;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_16)
    {
        g_checkedLegacyPrefix = a_api->read_table_row_v2 && a_api->game_ui;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_18)
    {
        g_checkedLegacyPrefix = a_api->raycast && a_api->play_animation && a_api->read_gamepads;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_20)
    {
        g_checkedLegacyPrefix = a_api->get_display_settings && a_api->set_display_settings;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_21)
    {
        g_checkedLegacyPrefix = a_api->get_hardware_status != nullptr;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_26)
    {
        g_checkedLegacyPrefix = a_api->visual_asset && a_api->set_animation_speed;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_27)
    {
        g_checkedLegacyPrefix = a_api->set_animation_parameter && a_api->report;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_28)
    {
        g_checkedLegacyPrefix = a_api->report_instance != nullptr;
    }
    if (g_checkedLegacyPrefix && g_legacyAbi == CUE_SCRIPT_ABI_VERSION_29)
    {
        g_checkedLegacyPrefix = a_api->create_object && a_api->change_component;
    }
    CueScriptStatus result{};
    result.code = g_checkedLegacyPrefix ? 0u : 1u;
    return result;
}

/// @brief ABI v10 以前では Lifecycle の代わりに有効状態だけを Module に渡す
CueScriptStatus CUE_SCRIPT_CALL legacy_set_active(void *, CueScriptInstance, std::uint32_t a_active) noexcept
{
    ++g_legacySetActiveCalls;
    if (a_active != 0)
    {
        ++g_legacyEnabled;
    }
    else
    {
        ++g_legacyDisabled;
    }
    return {};
}

/// @brief ABI 11 の有効化 Callback が旧 Engine API の大きさで呼び出されたことを確認する
CueScriptStatus CUE_SCRIPT_CALL legacy_enable(void *a_context, CueScriptInstance a_instance,
                                              const CueScriptEngineApi *a_api, CueScriptEntity a_entity) noexcept
{
    const auto status = legacy_start(a_context, a_instance, a_api, a_entity);
    if (status.code == 0)
    {
        ++g_legacyEnabled;
    }
    return status;
}

/// @brief ABI 11 の無効化 Callback にも同じ旧 Engine API が渡されることを確認する
CueScriptStatus CUE_SCRIPT_CALL legacy_disable(void *a_context, CueScriptInstance a_instance,
                                               const CueScriptEngineApi *a_api, CueScriptEntity a_entity) noexcept
{
    const auto status = legacy_start(a_context, a_instance, a_api, a_entity);
    if (status.code == 0)
    {
        ++g_legacyDisabled;
    }
    return status;
}

/// @brief 旧 DLL の版で定義されていた領域だけを書き込む
CueScriptStatus CUE_SCRIPT_CALL legacy_property_info(void *, std::uint32_t a_type, std::uint32_t a_index,
                                                    CueScriptPropertyInfo *a_output) noexcept
{
    CueScriptModuleApi native{};
    (void)g_module->get_api(CUE_SCRIPT_ABI_VERSION, native);
    CueScriptPropertyInfo property{};
    const auto status = native.property_info(native.context, a_type, a_index, &property);
    if (status.code == 0)
    {
        a_output->propertyId = property.propertyId;
        a_output->displayName = property.displayName;
        a_output->defaultValue = property.defaultValue;
        if (g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_6)
        {
            a_output->isEditable = property.isEditable;
            a_output->isPersistent = property.isPersistent;
        }
        if (g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_9)
        {
            a_output->data = property.data;
            a_output->optionCount = property.optionCount;
        }
        if (g_legacyAbi >= CUE_SCRIPT_ABI_VERSION_13)
        {
            a_output->assetKind = property.assetKind;
        }
    }
    return status;
}

/// @brief SDK の登録を公開する C 互換入口。Fixture 所有者は Runtime より長く生存する
CueScriptStatus CUE_SCRIPT_CALL entry(std::uint32_t a_version, CueScriptModuleApi *a_api) noexcept
{
    g_lastAbiRequest = a_version;
    ++g_abiRequests;
    if (!g_module || !a_api)
    {
        CueScriptStatus error{};
        error.code = 1;
        return error;
    }
    if (g_legacyAbi != 0)
    {
        if (a_version != g_legacyAbi)
            return g_module->get_api(0, *a_api);
        const auto status = g_module->get_api(CUE_SCRIPT_ABI_VERSION, *a_api);
        a_api->abiVersion = a_version;
        const bool hasLifecycle = a_version >= CUE_SCRIPT_ABI_VERSION_11;
        if (a_version < CUE_SCRIPT_ABI_VERSION_25)
        {
            a_api->begin_update = nullptr;
        }
        if (a_version < CUE_SCRIPT_ABI_VERSION_26)
        {
            a_api->effect_event = nullptr;
        }
        if (a_version <= CUE_SCRIPT_ABI_VERSION_28)
        {
            a_api->callback_mask = nullptr;
            a_api->phase = nullptr;
            a_api->property_info = legacy_property_info;
        }
        else
        {
            // 版 29 は phase も旧 DLL の入口。現行の Module に旧版の Engine API を渡さない
            a_api->phase = [](void *a_context, CueScriptInstance a_instance, const CueScriptEngineApi *a_engine,
                              CueScriptEntity a_entity, CueScriptUpdateContext, std::uint32_t a_phase, std::uint32_t)
            {
                if (a_phase == CUE_SCRIPT_FIXED_UPDATE)
                {
                    ++g_legacyFixedUpdates;
                }
                return legacy_start(a_context, a_instance, a_engine, a_entity);
            };
        }
        a_api->timeline_event = nullptr;
        a_api->structSize = a_version >= CUE_SCRIPT_ABI_VERSION_29   ? offsetof(CueScriptModuleApi, timeline_event)
                            : a_version >= CUE_SCRIPT_ABI_VERSION_26 ? offsetof(CueScriptModuleApi, callback_mask)
                            : a_version >= CUE_SCRIPT_ABI_VERSION_25 ? offsetof(CueScriptModuleApi, effect_event)
                            : a_version >= CUE_SCRIPT_ABI_VERSION_23 ? offsetof(CueScriptModuleApi, begin_update)
                            : a_version >= CUE_SCRIPT_ABI_VERSION_15 ? offsetof(CueScriptModuleApi, animation_event)
                            : hasLifecycle                           ? offsetof(CueScriptModuleApi, collision)
                            : a_version >= CUE_SCRIPT_ABI_VERSION_9
                                ? offsetof(CueScriptModuleApi, enable)
                                : offsetof(CueScriptModuleApi, set_extended_property);
        a_api->start = legacy_start;
        a_api->update = [](void *a_context, CueScriptInstance a_instance, const CueScriptEngineApi *a_engine,
                           CueScriptEntity a_entity, CueScriptUpdateContext)
        {
            return legacy_start(a_context, a_instance, a_engine, a_entity);
        };
        a_api->stop = legacy_start;
        a_api->set_active = legacy_set_active;
        a_api->enable = hasLifecycle ? legacy_enable : nullptr;
        a_api->disable = hasLifecycle ? legacy_disable : nullptr;
        if (a_version < CUE_SCRIPT_ABI_VERSION_15)
        {
            a_api->collision = nullptr;
        }
        return status;
    }
    const auto status = g_module->get_api(a_version, *a_api);
    if (status.code == 0 && g_configurationOverride)
        a_api->configuration = *g_configurationOverride;
    return status;
}

/// @brief 前 Test の全 World 破棄後に静的 Module と観測値を作り直す
bool reset_module()
{
    g_module.reset();
    g_configurationOverride.reset();
    g_legacyAbi = 0;
    g_legacyEnabled = 0;
    g_legacyDisabled = 0;
    g_legacySetActiveCalls = 0;
    g_legacyFixedUpdates = 0;
    g_lastAbiRequest = 0;
    g_abiRequests = 0;
    g_checkedLegacyPrefix = false;
    g_counters = {};
    cue::ScriptTypeDescriptor type{
        "test.move", "Move", 1, {{"speed", "Speed", cue::ScriptPropertyKind::Number, 2, false}}};
    auto module = cue::ScriptModule::create({cue::make_script_registration<Move>(std::move(type))});
    if (!module.has_value())
        return false;
    g_module = module.take_value();
    return true;
}

/// @brief 明示値を省略し、Module に登録した既定値を利用する割当を作る
cue::ScriptDescriptor assignment(const char *a_instanceId = k_firstScriptId)
{
    cue::ScriptDescriptor result;
    result.instanceId = a_instanceId;
    result.typeId = "test.move";
    return result;
}

struct Fixture final
{
    std::unique_ptr<cue::World> world;
    cue::ScriptSystem *scripts = nullptr;
    cue::SceneInstanceHandle instance;
    cue::EntityHandle entity;
};

/// @brief Scene の保存値を実体化し、Script の開始直前まで準備する
cue::Result<Fixture> prepare(std::vector<cue::ScriptDescriptor> a_scripts, cue::scriptDiagnosticCallback a_report = {},
                            cue::ResourceManager *a_assets = nullptr, cue::InputActionMap a_inputActions = {},
                            cue::ScriptSceneServices a_scenes = {}, cue::ScriptAudioServices a_audio = {},
                            cue::ScriptDisplayState *a_display = nullptr, cue::JobSystem *a_bindingJobs = nullptr)
{
    using namespace cue;
    auto module = RuntimeGameModule::from_static(entry);
    if (!module.has_value())
        return Result<Fixture>::failure(*module.try_error());
    auto system = ScriptSystem::create(module.take_value(), std::move(a_report), a_assets, std::move(a_scenes),
                                       std::move(a_inputActions), std::move(a_audio), a_display, {}, a_bindingJobs);
    auto created = World::create();
    if (!system.has_value() || !created.has_value())
        return Result<Fixture>::failure({ErrorCategory::Fatal, "Fixture.prepare"});
    Fixture fixture;
    fixture.world = created.take_value();
    fixture.scripts = system.try_value()->get();
    auto added = fixture.world->add_system(system.take_value());
    if (!added.has_value())
        return Result<Fixture>::failure(*added.try_error());
    SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Script Scene";
    SceneObjectDescriptor object;
    object.objectId = k_objectId;
    object.name = "Cube";
    object.transform.emplace();
    object.scripts = std::move(a_scripts);
    descriptor.objects.push_back(std::move(object));
    auto scene = Scene::create(std::move(descriptor));
    if (!scene.has_value())
        return Result<Fixture>::failure(*scene.try_error());
    auto instance = instantiate_scene(*scene.try_value(), *fixture.world);
    if (!instance.has_value())
        return Result<Fixture>::failure(*instance.try_error());
    fixture.instance = *instance.try_value();
    auto attached = attach_scene_scripts(*scene.try_value(), *fixture.world, fixture.instance);
    if (!attached.has_value())
        return Result<Fixture>::failure(*attached.try_error());
    auto entity = fixture.world->find_by_id(fixture.instance, k_objectId);
    if (!entity.has_value())
        return Result<Fixture>::failure(*entity.try_error());
    fixture.entity = *entity.try_value();
    return Result<Fixture>::success(std::move(fixture));
}

/// @brief 既定値の適用、無効化と再有効化、値変更、削除時回収を検証する
int test_lifecycle()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto script = assignment();
    script.isEnabled = false;
    auto prepared = prepare({script});
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_counters.created == 1 && g_counters.setters == 1 && g_counters.started == 0);
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && g_counters.updated == 0 && g_counters.setters == 1);
    auto component = world.get_component<ScriptComponent>(fixture.entity);
    CUE_RUNTIME_SCRIPT_CHECK(component.has_value());
    script.isEnabled = true;
    CUE_RUNTIME_SCRIPT_CHECK((*component.try_value())->set_scripts({script}).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && g_counters.started == 1 && g_counters.updated == 1);
    CUE_RUNTIME_SCRIPT_CHECK(world.set_active(fixture.entity, false).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && g_counters.updated == 1);
    CUE_RUNTIME_SCRIPT_CHECK(world.set_active(fixture.entity, true).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && g_counters.started == 1 && g_counters.updated == 2);
    script.isEnabled = false;
    CUE_RUNTIME_SCRIPT_CHECK((*component.try_value())->set_scripts({script}).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && g_counters.updated == 2);
    script.isEnabled = true;
    CUE_RUNTIME_SCRIPT_CHECK((*component.try_value())->set_scripts({script}).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && g_counters.started == 1 && g_counters.setters == 1);

    const ScriptPropertyValue speed{"speed", ScriptPropertyKind::Number, 5, false};
    CUE_RUNTIME_SCRIPT_CHECK(fixture.scripts->set_property(world, fixture.entity, k_firstScriptId, speed).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_counters.setters == 2);
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && g_counters.setters == 2);
    auto transform = world.get_component<TransformComponent>(fixture.entity);
    CUE_RUNTIME_SCRIPT_CHECK(transform.has_value() && (*transform.try_value())->local().position.x == 11);
    CUE_RUNTIME_SCRIPT_CHECK(!(*transform.try_value())->is_dirty());
    CUE_RUNTIME_SCRIPT_CHECK(
        !fixture.scripts
             ->set_property(world, fixture.entity, k_firstScriptId, {"missing", ScriptPropertyKind::Number, 1, false})
             .has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_counters.setters == 2);

    bool wrongThread = false;
    std::thread other(
        [&]()
        {
            auto changed = fixture.scripts->set_property(world, fixture.entity, k_firstScriptId, speed);
            wrongThread = !changed.has_value() && changed.try_error()->category == ErrorCategory::WrongThread;
        });
    other.join();
    CUE_RUNTIME_SCRIPT_CHECK(wrongThread && g_counters.setters == 2);
    CUE_RUNTIME_SCRIPT_CHECK(world.destroy_entity(fixture.entity).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_counters.stopped == 1 && g_counters.destroyed == 1 && g_counters.stoppedDeadEntity == 1);
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value() && world.shutdown().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_counters.stopped == 1 && g_counters.destroyed == 1);
    return 0;
}

struct StateObservations final
{
    std::shared_ptr<cue::MemoryBudget> budget;
    std::array<cue::ManagedRef, 2> roots{};
    std::array<std::weak_ptr<const void>, 2> lifetimes{};
    unsigned starts = 0;
    unsigned updates = 0;
    unsigned disables = 0;
};

// テスト用の静的 Module から生成された実体の参照失効・確保量を外側から観測する
StateObservations g_states;

class StateBehaviour final : public cue::Behaviour
{
  public:
    /// @brief C# から生成されるクラスと同じ Scope とフィールドを用い、自己参照を生存させる
    void start() override
    {
        cue::ManagedStateHeap::Scope scope(m_heap, m_roots);
        if (g_states.starts >= g_states.roots.size())
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "StateBehaviour.restart"};
        }
        m_index = g_states.starts++;
        m_roots[0] = m_heap.create(41.0);
        m_heap.get(m_roots[0]).next = m_roots[0];
        g_states.roots[m_index] = m_roots[0];
        g_states.lifetimes[m_index] = m_heap.lifetime();
    }

    /// @brief 一時循環を大量に生成し、前回のコールバックの一時値が残っていないことを検査する
    void update() override
    {
        cue::ManagedStateHeap::Scope scope(m_heap, m_roots);
        auto &state = m_heap.get(m_roots[0]);
        if (m_heap.count() != 1 || state.value != 41.0 + m_updates || !m_heap.same(state.next, g_states.roots[m_index]))
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "StateBehaviour.root"};
        }
        state.value += 1.0;
        ++m_updates;
        // 個別では枠内に収まり、2 本とも無効化すると合計が 1 更新の返却枠を超える
        constexpr auto k_temporaryCount = 640 * cue::ManagedHeap<cue::ManagedState>::page_capacity();
        for (std::size_t i = 0; i < k_temporaryCount; ++i)
        {
            const auto temporary = m_heap.create();
            m_heap.get(temporary).next = temporary;
        }
        ++g_states.updates;
    }

    /// @brief 無効化の時点ではフィールドだけが生存し、再有効化で引き継がれる
    void on_disable() override
    {
        cue::ManagedStateHeap::Scope scope(m_heap, m_roots, true, managed_page_queue());
        if (m_heap.count() == 1 && m_heap.same(m_roots.front(), g_states.roots[m_index]))
        {
            ++g_states.disables;
        }
    }

  private:
    cue::ManagedStateHeap m_heap{cue::MemoryAllocatorDesc{.budget = g_states.budget}};
    std::array<cue::ManagedRef, 1> m_roots;
    unsigned m_index = 0;
    unsigned m_updates = 0;
};

/// @brief Script 削除、Scene 破棄、World 停止の各経路で、再利用待ちを含む全 Page が返ることを確認する
int test_managed_state_lifetime()
{
    using namespace cue;
    using namespace std::chrono_literals;
    enum class Exit
    {
        Remove,
        Unload,
        Shutdown
    };
    auto budget = std::make_shared<MemoryBudget>();
    for (auto exit : {Exit::Remove, Exit::Unload, Exit::Shutdown})
    {
        CUE_RUNTIME_SCRIPT_CHECK(reset_module());
        g_states = {budget};
        auto module = ScriptModule::create({make_script_registration<StateBehaviour>({"test.state", "State", 1, {}})});
        CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
        g_module = module.take_value();
        auto script = assignment();
        script.typeId = "test.state";
        auto other = assignment(k_secondScriptId);
        other.typeId = script.typeId;
        auto prepared = prepare({script, other});
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        auto &world = *fixture.world;
        CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value() && world.update(1ms).has_value());
        const auto allocated = budget->statistics().allocatedBytes;
        CUE_RUNTIME_SCRIPT_CHECK(allocated > 8192 && g_states.updates == 2);
        auto component = world.get_component<ScriptComponent>(fixture.entity);
        CUE_RUNTIME_SCRIPT_CHECK(component.has_value());
        script.isEnabled = other.isEnabled = false;
        CUE_RUNTIME_SCRIPT_CHECK((*component.try_value())->set_scripts({script, other}).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_states.updates == 2 && g_states.disables == 2);
        CUE_RUNTIME_SCRIPT_CHECK(!g_states.lifetimes[0].expired() && !g_states.lifetimes[1].expired());
        const auto pending = budget->statistics().allocatedBytes;
        CUE_RUNTIME_SCRIPT_CHECK(pending > 8192 && pending < allocated && allocated - pending <= 1024 * 4096);
        // 更新できるインスタンスが 0 件でも Module の返却待ちは処理する
        for (int i = 0; i < 64 && budget->statistics().allocatedBytes > 8192; ++i)
        {
            CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_states.updates == 2 && g_states.disables == 2);
        }
        CUE_RUNTIME_SCRIPT_CHECK(budget->statistics().allocatedBytes == 8192);
        script.isEnabled = other.isEnabled = true;
        CUE_RUNTIME_SCRIPT_CHECK((*component.try_value())->set_scripts({script, other}).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_states.updates == 4 && g_states.starts == 2);
        CUE_RUNTIME_SCRIPT_CHECK(budget->statistics().allocatedBytes == allocated);
        if (exit == Exit::Remove)
        {
            CUE_RUNTIME_SCRIPT_CHECK(world.remove_component<ScriptComponent>(fixture.entity).has_value());
        }
        else if (exit == Exit::Unload)
        {
            CUE_RUNTIME_SCRIPT_CHECK(world.destroy_scene_instance(fixture.instance).has_value());
        }
        CUE_RUNTIME_SCRIPT_CHECK((exit == Exit::Shutdown ? world.shutdown() : world.update(1ms)).has_value());
        const auto stats = budget->statistics();
        CUE_RUNTIME_SCRIPT_CHECK(g_states.lifetimes[0].expired() && g_states.lifetimes[1].expired() &&
                                 g_states.disables == 4);
        CUE_RUNTIME_SCRIPT_CHECK(!stats.pendingBytes && !stats.allocatedBytes && !stats.retainedBytes &&
                                 stats.allocationCount == stats.releaseCount);
        CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    }
    g_states = {};
    return 0;
}

/// @brief 同一 Entity の複数割当と同じ Scene の別 Instance が独立して動くことを確認する
int test_multiple_and_instances()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto first = assignment();
    auto second = assignment(k_secondScriptId);
    second.properties.push_back({"speed", ScriptPropertyKind::Number, 3, false});
    auto prepared = prepare({first, second});
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Script Scene";
    SceneObjectDescriptor object;
    object.objectId = k_objectId;
    object.name = "Cube";
    object.transform.emplace();
    object.scripts = {first, second};
    descriptor.objects.push_back(std::move(object));
    auto scene = Scene::create(std::move(descriptor));
    CUE_RUNTIME_SCRIPT_CHECK(scene.has_value());
    auto extra = instantiate_scene(*scene.try_value(), world);
    CUE_RUNTIME_SCRIPT_CHECK(extra.has_value() && *extra.try_value() != fixture.instance);
    CUE_RUNTIME_SCRIPT_CHECK(attach_scene_scripts(*scene.try_value(), world, *extra.try_value()).has_value());
    auto extraEntity = world.find_by_name(*extra.try_value(), "Cube");
    CUE_RUNTIME_SCRIPT_CHECK(extraEntity.has_value() && *extraEntity.try_value() != fixture.entity);
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_counters.created == 4 && g_counters.started == 4 && g_counters.setters == 6 &&
                             g_counters.updated == 0);
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && g_counters.updated == 4 && g_counters.setters == 6);
    const CueScriptTimelineEvent notice{{"Timeline", 8},
                                        {"Event", 5},
                                        {"Track", 5},
                                        {},
                                        {"Flash", 5},
                                        0.5,
                                        static_cast<std::int32_t>(ScriptTimelineAction::Restore),
                                        static_cast<std::int32_t>(ScriptTimelineKind::Effect)};
    CUE_RUNTIME_SCRIPT_CHECK(fixture.scripts->dispatch_timeline_event(world, *extra.try_value(), notice).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(
        g_counters.timelineRecipients ==
        std::vector<std::uint32_t>{extraEntity.try_value()->index, extraEntity.try_value()->index});
    auto left = world.get_component<TransformComponent>(fixture.entity);
    auto right = world.get_component<TransformComponent>(*extraEntity.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(left.has_value() && right.has_value() && (*left.try_value())->local().position.x == 5 &&
                             (*right.try_value())->local().position.x == 5);
    CUE_RUNTIME_SCRIPT_CHECK(fixture.scripts
                                 ->set_property(world, *extraEntity.try_value(), k_firstScriptId,
                                                {"speed", ScriptPropertyKind::Number, 7, false})
                                 .has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value());
    CUE_RUNTIME_SCRIPT_CHECK((*left.try_value())->local().position.x == 10 &&
                             (*right.try_value())->local().position.x == 15);
    CUE_RUNTIME_SCRIPT_CHECK(world.destroy_scene_instance(fixture.instance).has_value() &&
                             world.update(1s).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_counters.stopped == 2 && g_counters.destroyed == 2);
    CUE_RUNTIME_SCRIPT_CHECK(fixture.scripts->dispatch_timeline_event(world, fixture.instance, notice).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_counters.timelineRecipients.size() == 2);
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value() && g_counters.stopped == 4 && g_counters.destroyed == 4);
    return 0;
}

/// @brief 同じ型の割当順を逆転すると start と update の実行順も逆転することを確認する
int verify_script_order(cue::JobSystem *a_bindingJobs)
{
    using namespace cue;
    using namespace std::chrono_literals;
    auto first = assignment();
    auto second = assignment(k_secondScriptId);
    first.properties.push_back({"speed", ScriptPropertyKind::Number, 3, false});
    second.properties.push_back({"speed", ScriptPropertyKind::Number, 7, false});
    for (const auto &order : {std::vector{first, second}, std::vector{second, first}})
    {
        CUE_RUNTIME_SCRIPT_CHECK(reset_module());
        auto prepared = prepare(order, {}, nullptr, {}, {}, {}, nullptr, a_bindingJobs);
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        const double lastSpeed = order.back().properties.front().number;
        CUE_RUNTIME_SCRIPT_CHECK(fixture.world->initialize().has_value());
        CUE_RUNTIME_SCRIPT_CHECK(g_counters.started == 2 && g_counters.lastStartedSpeed == lastSpeed);
        CUE_RUNTIME_SCRIPT_CHECK(fixture.world->update(1s).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(g_counters.updated == 2 && g_counters.lastUpdatedSpeed == lastSpeed);
        fixture.scripts->invalidate_schedule();
        CUE_RUNTIME_SCRIPT_CHECK(fixture.world->update(1s).has_value() && fixture.scripts->schedule_builds() == 2);
        CUE_RUNTIME_SCRIPT_CHECK(g_counters.started == 2 && g_counters.updated == 4 &&
                                 g_counters.lastUpdatedSpeed == lastSpeed);
        // 設定の所有元とスロットが同じでも、世代の変化だけで旧 Instance を回収する
        auto &world = *fixture.world;
        auto component = world.get_component<ScriptComponent>(fixture.entity);
        CUE_RUNTIME_SCRIPT_CHECK(component.has_value());
        const auto retained = **component.try_value();
        auto duplicate = world.create_entity(fixture.instance, "59b9559f-4b65-458d-9cde-00a57296e077", "Cube");
        CUE_RUNTIME_SCRIPT_CHECK(duplicate.has_value());
        auto ambiguous = world.find_by_name(fixture.instance, "Cube");
        CUE_RUNTIME_SCRIPT_CHECK(!ambiguous.has_value() && ambiguous.try_error()->operation == "World.find.ambiguous_name");
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && fixture.scripts->schedule_builds() == 2);
        CUE_RUNTIME_SCRIPT_CHECK(world.destroy_entity(fixture.entity).has_value());
        auto replacement = world.create_entity(fixture.instance, k_objectId, "Cube");
        CUE_RUNTIME_SCRIPT_CHECK(replacement.has_value() && replacement.try_value()->index == fixture.entity.index &&
                                 replacement.try_value()->generation != fixture.entity.generation);
        CUE_RUNTIME_SCRIPT_CHECK(world.add_component<TransformComponent>(*replacement.try_value()).has_value());
        auto restored = world.add_component<ScriptComponent>(*replacement.try_value());
        CUE_RUNTIME_SCRIPT_CHECK(restored.has_value());
        **restored.try_value() = retained;
        CUE_RUNTIME_SCRIPT_CHECK(world.destroy_entity(*duplicate.try_value()).has_value());
        auto current = world.find_by_name(fixture.instance, "Cube");
        CUE_RUNTIME_SCRIPT_CHECK(current.has_value() && *current.try_value() == *replacement.try_value());
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1s).has_value() && fixture.scripts->schedule_builds() == 3);
        CUE_RUNTIME_SCRIPT_CHECK(g_counters.started == 4 && g_counters.updated == 8 && g_counters.stopped == 2 &&
                                 g_counters.destroyed == 2 && g_counters.lastUpdatedSpeed == lastSpeed);
        CUE_RUNTIME_SCRIPT_CHECK(fixture.world->shutdown().has_value());
    }
    return 0;
}

/// @brief 逐次実行と実 Worker の割当順を照合し、依存、競合、部分投入失敗時の回収を検証する
int test_script_order()
{
    using namespace cue;
    CUE_RUNTIME_SCRIPT_CHECK(verify_script_order(nullptr) == 0);
#if defined(_WIN32)
    auto services = create_windows_thread_services();
    CUE_RUNTIME_SCRIPT_CHECK(services.has_value());
    auto &threads = *services.try_value();
    auto jobs = JobSystem::create({2}, *threads.threadFactory, *threads.waiter);
    CUE_RUNTIME_SCRIPT_CHECK(jobs.has_value());
    auto *pool = jobs.try_value()->get();
    CUE_RUNTIME_SCRIPT_CHECK(verify_script_order(pool) == 0);

    ScriptTypeDescriptor type{"test.move", "Move", 1, {{"speed", "Speed", ScriptPropertyKind::Number, 2, false}}};
    const auto first = assignment();
    auto second = assignment(k_secondScriptId);
    second.properties.push_back({"speed", ScriptPropertyKind::Number, 7, false});
    // 二つの範囲が同じ入力を読んでも、出力先は共有しない。最後は先行二件の成功後に実行する
    const std::array<ScriptBindingInput, 3> inputs{{{&first, &type}, {&second, &type}, {&first, &type}}};
    constexpr std::array<std::size_t, 2> dependencies{0, 1};
    const std::array<ScriptBindingJob, 3> plan{{{0, 2, 1}, {0, 1, 1}, {1, 0, 1, dependencies}}};
    auto sequential = resolve_script_bindings(inputs, plan);
    auto parallel = resolve_script_bindings(inputs, plan, pool);
    CUE_RUNTIME_SCRIPT_CHECK(sequential.has_value() && parallel.has_value() &&
                             *sequential.try_value() == *parallel.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(parallel.try_value()->at(0).properties.at(0).number == 7 &&
                             parallel.try_value()->at(1).properties.at(0).number == 2 &&
                             parallel.try_value()->at(2).instanceId == k_firstScriptId && first.properties.empty());
    auto invalid = plan;
    invalid[1].writeBegin = 2;
    auto conflict = resolve_script_bindings(inputs, invalid, pool);
    CUE_RUNTIME_SCRIPT_CHECK(!conflict.has_value() && conflict.try_error()->operation == "ScriptBinding.conflict");
    invalid = plan;
    invalid[0].dependencies = dependencies;
    auto cycle = resolve_script_bindings(inputs, invalid, pool);
    CUE_RUNTIME_SCRIPT_CHECK(!cycle.has_value() && cycle.try_error()->operation == "ScriptBinding.dependency");
    invalid = plan;
    invalid[2].readBegin = (std::numeric_limits<std::size_t>::max)();
    CUE_RUNTIME_SCRIPT_CHECK(!resolve_script_bindings(inputs, invalid, pool).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(!resolve_script_bindings(inputs, std::span(plan).first(2), pool).has_value());
    auto unknown = inputs;
    unknown[0].type = nullptr;
    auto failed = resolve_script_bindings(unknown, plan, pool);
    auto expected = resolve_script_bindings(unknown, plan);
    CUE_RUNTIME_SCRIPT_CHECK(!failed.has_value() && !expected.has_value() &&
                             failed.try_error()->operation == expected.try_error()->operation);
    auto nested = pool->submit([&](std::stop_token)
    {
        auto result = resolve_script_bindings(inputs, plan, pool);
        return !result.has_value() && result.try_error()->operation == "ScriptBinding.reentry"
                   ? Result<void>::success()
                   : Result<void>::failure({ErrorCategory::InvalidState, "ScriptBindingTest.reentry"});
    });
    CUE_RUNTIME_SCRIPT_CHECK(nested.has_value() && pool->wait(*nested.try_value()).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(pool->shutdown().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(!resolve_script_bindings(inputs, plan, pool).has_value());

    // Worker なしで投入を一つに制限すると、二件目は確実に満杯になる。回収後は再び一件実行できる
    auto limitedServices = create_windows_thread_services();
    CUE_RUNTIME_SCRIPT_CHECK(limitedServices.has_value());
    auto &limitedThreads = *limitedServices.try_value();
    auto limited = JobSystem::create({0, 1}, *limitedThreads.threadFactory, *limitedThreads.waiter);
    CUE_RUNTIME_SCRIPT_CHECK(limited.has_value());
    auto *inlinePool = limited.try_value()->get();
    auto full = resolve_script_bindings(inputs, plan, inlinePool);
    CUE_RUNTIME_SCRIPT_CHECK(!full.has_value() && full.try_error()->operation == "JobSystem.submit.full");
    const std::array<ScriptBindingJob, 1> single{{{0, 0, inputs.size()}}};
    CUE_RUNTIME_SCRIPT_CHECK(resolve_script_bindings(inputs, single, inlinePool).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(inlinePool->shutdown().has_value());
#endif
    return 0;
}

#if defined(_WIN32)
constexpr std::string_view k_runtimeTexture = "4ef37aaa-04aa-4b1d-b581-eb6a16fa363e";
constexpr std::string_view k_leavingSceneTexture = "45fd3275-49ca-4fcb-a2ff-9e38ec516dbe";

/// @brief 同じ型の Script が異なる Scene で使用した参照と状態を Owner Thread で観測する
struct AssetSceneProbe final
{
    std::array<CueScriptAssetRequest, 2> tickets{};
    std::array<cue::ScriptAssetStatus, 2> states{};
    std::array<bool, 2> rejectedOther{};
    std::array<std::size_t, 2> updates{};
    std::size_t count = 0;
    bool shouldBind = false;
    bool didBind = false;
    bool shouldClear = false;
    bool shouldPrefetchBeforeLeaving = false;
    cue::ScriptAssetRequest pendingPrefetch;
} g_assetScenes;

class LoadSceneAsset final : public cue::Behaviour
{
  public:
    /// @brief 同じ ID を自身の Scene の所有として要求する
    void start() override
    {
        m_scene = g_assetScenes.count++;
        auto request = m_scene == 0 ? prefetch_asset(k_runtimeTexture, cue::ScriptAssetKind::Texture)
                                    : request_asset(k_runtimeTexture, cue::ScriptAssetKind::Texture);
        if (!request.has_value())
            throw *request.try_error();
        g_assetScenes.tickets.at(m_scene) = request.take_value();
    }
    /// @brief 自分の Scene は状態を読めるが、他の Scene の参照は借用できないことを確認する
    void update() override
    {
        const auto ticket = g_assetScenes.tickets.at(m_scene);
        if (m_scene != 0 || !g_assetScenes.didBind)
        {
            auto current = asset_status(ticket);
            if (!current.has_value())
                throw *current.try_error();
            g_assetScenes.states.at(m_scene) = current.take_value();
        }
        const auto otherTicket = g_assetScenes.tickets.at(1 - m_scene);
        g_assetScenes.rejectedOther.at(m_scene) = !asset_status(otherTicket).has_value();
        if (m_scene == 0 && g_assetScenes.shouldBind && !g_assetScenes.didBind)
        {
            if (set_base_color_texture(otherTicket).has_value())
                throw cue::Error{cue::ErrorCategory::InvalidState, "Test.foreign_texture_ticket"};
            auto bound = set_base_color_texture(ticket);
            if (!bound.has_value())
                throw *bound.try_error();
            auto released = release_asset(ticket);
            if (!released.has_value())
                throw *released.try_error();
            if (set_base_color_texture(ticket).has_value())
                throw cue::Error{cue::ErrorCategory::InvalidState, "Test.stale_texture_ticket"};
            g_assetScenes.didBind = true;
        }
        if (m_scene == 0 && g_assetScenes.shouldClear)
        {
            auto cleared = clear_base_color_texture();
            if (!cleared.has_value())
                throw *cleared.try_error();
            g_assetScenes.shouldClear = false;
        }
        if (m_scene == 0 && g_assetScenes.shouldPrefetchBeforeLeaving)
        {
            g_assetScenes.pendingPrefetch =
                prefetch_asset_async({std::string(k_leavingSceneTexture)}, cue::ScriptAssetKind::Texture);
            g_assetScenes.shouldPrefetchBeforeLeaving = false;
        }
        ++g_assetScenes.updates.at(m_scene);
    }

  private:
    std::size_t m_scene = 0;
};

/// @brief 実 World の別 Scene で重複要求を共有し、最後の Scene が消えるまで Asset を保持する
int test_asset_scene_lifetime()
{
    using namespace cue;
    using namespace std::chrono_literals;
    using textureResult = Result<std::shared_ptr<const TextureResource>>;
    g_assetScenes = {};
    std::atomic<unsigned> loads{0};
    std::atomic<bool> leavingStarted{false};
    std::atomic<bool> leavingCancelled{false};
    std::mutex observedMutex;
    std::weak_ptr<const TextureResource> observed;
    auto services = create_windows_thread_services();
    CUE_RUNTIME_SCRIPT_CHECK(services.has_value());
    auto manager = ResourceManager::create_async(
        { [&](const AssetId &a_id, std::stop_token a_stop)
          {
              if (a_id.text() == k_leavingSceneTexture)
              {
                  leavingStarted = true;
                  const auto deadline = std::chrono::steady_clock::now() + 3s;
                  while (!a_stop.stop_requested() && std::chrono::steady_clock::now() < deadline)
                  {
                      std::this_thread::sleep_for(1ms);
                  }
                  leavingCancelled = a_stop.stop_requested();
                  return textureResult::failure({ErrorCategory::InvalidState, "Test.scene_left"});
              }
              ++loads;
              TextureData data{1, 1, TextureColorSpace::Srgb, {std::byte{255}, {}, {}, std::byte{255}}};
              auto value = std::make_shared<const TextureResource>(TextureResource{std::move(data), a_id.text()});
              const std::lock_guard lock(observedMutex);
              observed = value;
              return textureResult::success(std::move(value));
          },
          [](const AssetId &, std::stop_token)
          { return Result<MaterialAsset>::failure({ErrorCategory::InvalidArgument, "Test.unexpected_material"}); },
          [](const AssetId &, std::stop_token)
          { return Result<ModelData>::failure({ErrorCategory::InvalidArgument, "Test.unexpected_model"}); } },
        *services.try_value()->threadFactory);
    CUE_RUNTIME_SCRIPT_CHECK(manager.has_value());
    auto module = ScriptModule::create({make_script_registration<LoadSceneAsset>({"test.asset", "Asset", 1, {}})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();

    auto script = assignment();
    script.typeId = "test.asset";
    auto prepared = prepare({script}, {}, manager.try_value()->get());
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    CUE_RUNTIME_SCRIPT_CHECK(world.add_component<CameraComponent>(fixture.entity).has_value() &&
                             world.add_component<MeshRendererComponent>(fixture.entity).has_value());
    auto extra = world.create_scene_instance("8d94c2b1-9b6a-435c-ade7-c01f473c3951");
    CUE_RUNTIME_SCRIPT_CHECK(extra.has_value() && *extra.try_value() != fixture.instance);
    auto entity = world.create_entity(*extra.try_value(), k_objectId, "Another Cube");
    CUE_RUNTIME_SCRIPT_CHECK(entity.has_value());
    auto scripts = world.add_component<ScriptComponent>(*entity.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(scripts.has_value() && (*scripts.try_value())->set_scripts({script}).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value() && g_assetScenes.count == 2);

    const auto deadline = std::chrono::steady_clock::now() + 3s;
    const auto allReady = []()
    {
        return std::ranges::all_of(g_assetScenes.states,
                                   [](ScriptAssetStatus a_state) { return a_state == ScriptAssetStatus::Ready; });
    };
    while (!allReady() && std::chrono::steady_clock::now() < deadline)
    {
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
        std::this_thread::sleep_for(1ms);
    }
    CUE_RUNTIME_SCRIPT_CHECK(allReady() && loads.load() == 1);
    CUE_RUNTIME_SCRIPT_CHECK(g_assetScenes.rejectedOther[0] && g_assetScenes.rejectedOther[1]);
    CUE_RUNTIME_SCRIPT_CHECK(g_assetScenes.tickets[0].value != g_assetScenes.tickets[1].value);

    // Texture の割当て後に Request を解放しても、描画 Snapshot は Component と独立して所有する
    g_assetScenes.shouldBind = true;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_assetScenes.didBind);
    auto extracted = extract_render_scene(world);
    CUE_RUNTIME_SCRIPT_CHECK(extracted.has_value() && extracted.try_value()->objects.size() == 1);
    std::optional<SceneRenderSnapshot> previous(extracted.take_value());
    CUE_RUNTIME_SCRIPT_CHECK(previous->objects.front().textureOverride &&
                             previous->objects.front().textureOverride->assetId == k_runtimeTexture);
    g_assetScenes.shouldClear = true;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && !g_assetScenes.shouldClear);
    const auto current = extract_render_scene(world);
    CUE_RUNTIME_SCRIPT_CHECK(current.has_value() && current.try_value()->objects.size() == 1 &&
                             !current.try_value()->objects.front().textureOverride);

    // Scene A が残っていても Script の Entity の破棄で、その要求だけを回収する
    g_assetScenes.shouldPrefetchBeforeLeaving = true;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
    const auto prefetchDeadline = std::chrono::steady_clock::now() + 3s;
    while (!leavingStarted && std::chrono::steady_clock::now() < prefetchDeadline)
    {
        std::this_thread::sleep_for(1ms);
    }
    CUE_RUNTIME_SCRIPT_CHECK(leavingStarted);
    CUE_RUNTIME_SCRIPT_CHECK(g_assetScenes.pendingPrefetch.status() == ScriptRequestStatus::Loading);
    CUE_RUNTIME_SCRIPT_CHECK(world.destroy_entity(fixture.entity).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_assetScenes.pendingPrefetch.status() == ScriptRequestStatus::Cancelled);
    const auto sceneAlive = world.is_alive(fixture.instance);
    CUE_RUNTIME_SCRIPT_CHECK(sceneAlive.has_value() && *sceneAlive.try_value());
    const auto cancelDeadline = std::chrono::steady_clock::now() + 3s;
    while (!leavingCancelled && std::chrono::steady_clock::now() < cancelDeadline)
    {
        std::this_thread::sleep_for(1ms);
    }
    CUE_RUNTIME_SCRIPT_CHECK(leavingCancelled);
    // Scene A を破棄した後も、同じ Asset を持つ Scene B は共有参照を維持する
    const auto secondUpdates = g_assetScenes.updates[1];
    CUE_RUNTIME_SCRIPT_CHECK(world.destroy_scene_instance(fixture.instance).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
    {
        const std::lock_guard lock(observedMutex);
        CUE_RUNTIME_SCRIPT_CHECK(!observed.expired() && g_assetScenes.states[1] == ScriptAssetStatus::Ready &&
                                 g_assetScenes.updates[1] == secondUpdates + 1);
    }
    // Scene B と既存 Snapshot の最後の参照がなくなった時点で CPU Texture を回収する
    CUE_RUNTIME_SCRIPT_CHECK(world.destroy_scene_instance(*extra.try_value()).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
    {
        const std::lock_guard lock(observedMutex);
        CUE_RUNTIME_SCRIPT_CHECK(!observed.expired());
    }
    previous.reset();
    const auto released = [&]()
    {
        const std::lock_guard lock(observedMutex);
        return observed.expired();
    };
    const auto releaseDeadline = std::chrono::steady_clock::now() + 3s;
    while (!released() && std::chrono::steady_clock::now() < releaseDeadline)
        std::this_thread::sleep_for(1ms);
    CUE_RUNTIME_SCRIPT_CHECK(released() && loads.load() == 1);
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    CUE_RUNTIME_SCRIPT_CHECK((*manager.try_value())->shutdown().has_value());
    return 0;
}
#endif

/// @brief GameObject の診断が Native API を介さず Host の注入 Callback へ届くことを確認する
int test_diagnostics()
{
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    g_counters.shouldReport = true;
    unsigned received = 0;
    std::uint32_t severity = 0;
    std::string message;
    auto prepared = prepare({assignment()},
                            [&](const cue::ScriptDiagnostic &a_diagnostic)
                            {
                                ++received;
                                severity = a_diagnostic.severity;
                                message = a_diagnostic.text;
                            });
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->initialize().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(received == 1 && severity == 2 && message == "fixture diagnostic");
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->shutdown().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(received == 1 && g_counters.stopped == 1 && g_counters.destroyed == 1);
    return 0;
}

class HardwareReader final : public cue::Behaviour
{
  public:
    /// @brief GPU を使わない実行環境でも start から未照会と非対応を区別できる
    void start() override
    {
        const auto status = hardware_status(cue::HardwareFeature::Tearing);
        if (status.reason == cue::HardwareReason::Unknown)
        {
            report(0, "unknown");
        }
        else if (!status.isSupported && !status.isAvailable && status.isRequested && !status.isEnabled &&
                 status.reason == cue::HardwareReason::Unsupported)
        {
            report(0, "fallback");
        }
    }

    /// @brief 表示要求を書き換えずに実効状態だけ変更した場合も最新の値を返す
    void update() override
    {
        const auto status = hardware_status(cue::HardwareFeature::Tearing);
        if (status.isSupported && status.isAvailable && status.isRequested && status.isEnabled &&
            status.reason == cue::HardwareReason::None)
        {
            report(0, "enabled");
        }
    }
};

/// @brief Host なし、非対応、実行中に利用可能になった各状態を実際の Script ABI で照会する
int test_hardware_api()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto module = ScriptModule::create({make_script_registration<HardwareReader>("test.hardware", "Hardware", 1, {})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    auto script = assignment();
    script.typeId = "test.hardware";
    std::string observed;
    const auto receive = [&](const cue::ScriptDiagnostic &a_diagnostic) { observed = a_diagnostic.text; };
    {
        auto prepared = prepare({script}, receive);
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        CUE_RUNTIME_SCRIPT_CHECK(fixture.world->initialize().has_value() && observed == "unknown");
        CUE_RUNTIME_SCRIPT_CHECK(fixture.world->shutdown().has_value());
    }
    ScriptDisplayState display;
    auto &tearing = display.hardware.features[static_cast<std::size_t>(HardwareFeature::Tearing)];
    tearing = {false, false, true, false, HardwareReason::Unsupported};
    auto prepared = prepare({script}, receive, nullptr, {}, {}, {}, &display);
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->initialize().has_value() && observed == "fallback");
    tearing = {true, true, true, true, HardwareReason::None};
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->update(1ms).has_value() && observed == "enabled");
    CUE_RUNTIME_SCRIPT_CHECK(display.revision == 0 && fixture.world->shutdown().has_value());
    return 0;
}

// テストの World が所有する 2 配置の世代付き ID だけを検査用 Script に渡す
std::array<CueScriptSceneInstance, 2> g_splineInstances{};

class ReadSpline final : public cue::Behaviour
{
  public:
    /// @brief 同じ Object ID の別配置と無効な距離、対象の破棄後の再照会を ABI 越しに検査する
    void update() override
    {
        auto self = game_object();
        auto first = self.find_by_id(g_splineInstances[0], k_objectId);
        auto second = cue::script::require(self.find_by_id(g_splineInstances[1], k_objectId));
        const auto info = cue::script::require(second.get_component<cue::ScriptSpline>());
        const auto sample = cue::script::require(second.sample_spline(3));
        const auto travel = cue::script::require(second.travel_spline(1, 9, "Gate"));
        if (self.travel_spline(0, 1).has_value() || second.travel_spline(0, 1, "Missing").has_value() ||
            second.travel_spline(1, 0).has_value() || second.travel_spline(0, std::numeric_limits<double>::quiet_NaN()).has_value() ||
            travel.length != 8 || travel.duration != 4 || travel.loops != 2 || travel.markerCrossings != 2 ||
            travel.startDistance != 2 || travel.distance != 2 || travel.position.x != 12 || !travel.loop || travel.isFinished)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Spline.travel"};
        }
        if (self.spline().has_value() || self.sample_spline(1).has_value() ||
            second.sample_spline(std::numeric_limits<double>::quiet_NaN()).has_value() ||
            second.sample_spline(std::numeric_limits<double>::infinity()).has_value() ||
            info.length != 8 || info.isClosed || sample.position != cue::math::float3{13, 0, 0} ||
            sample.tangent != cue::math::float3{1, 0, 0})
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Spline.second"};
        }
        if (!m_previous.world)
        {
            auto object = cue::script::require(std::move(first));
            if (cue::script::require(object.spline()).length != 4 ||
                cue::script::require(object.travel_spline(0, 9, "Gate")).markerCrossings != 5 ||
                cue::script::require(object.sample_spline(3)).position.x != 3)
            {
                throw cue::Error{cue::ErrorCategory::InvalidState, "Spline.first"};
            }
            m_previous = object.handle();
            report(0, "two paths");
            return;
        }
        if (first.has_value() || self.resolve(m_previous).has_value())
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Spline.stale"};
        }
        report(0, "remaining path");
    }

  private:
    CueScriptEntity m_previous{};
};

/// @brief 前の配置を破棄しても同じ Prefab の別配置を Script から参照できる
int test_spline_api()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto module = ScriptModule::create({make_script_registration<ReadSpline>("test.rail", "Rail", 1, {})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    auto script = assignment();
    script.typeId = "test.rail";
    std::string observed;
    auto prepared = prepare({script}, [&](const ScriptDiagnostic &a_diagnostic) { observed = a_diagnostic.text; });
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    SceneDescriptor descriptor;
    descriptor.sceneId = "f96eb2ab-01ef-4bab-ae29-75c51924cc47";
    descriptor.name = "Rails";
    SceneObjectDescriptor rail;
    rail.objectId = k_objectId;
    rail.name = "Rail";
    rail.spline = SceneSplineDescriptor{{{}, {{4, 0, 0}}}, false};
    rail.spline->points[0].speed = 2;
    rail.spline->motion = {true, {{"Gate", 2}}};
    descriptor.objects.push_back(std::move(rail));
    auto prefab = Prefab::create(std::move(descriptor));
    CUE_RUNTIME_SCRIPT_CHECK(prefab.has_value());
    const std::array overrides{PrefabTransformOverride{k_objectId, {{10, 0, 0}, {}, {2, 1, 1}}}};
    auto first = instantiate_prefab(*prefab.try_value(), world);
    auto second = instantiate_prefab(*prefab.try_value(), world, overrides);
    CUE_RUNTIME_SCRIPT_CHECK(first.has_value() && second.has_value());
    const auto handle = [](SceneInstanceHandle a_scene)
    {
        return CueScriptSceneInstance{a_scene.world, a_scene.index, a_scene.generation};
    };
    g_splineInstances = {handle(*first.try_value()), handle(*second.try_value())};
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value() && world.update(16ms).has_value() &&
                             observed == "two paths");
    CUE_RUNTIME_SCRIPT_CHECK(world.destroy_scene_instance(*first.try_value()).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(16ms).has_value() && observed == "remaining path");
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    return 0;
}

class DriveMaterial final : public cue::Behaviour
{
  public:
    /// @brief 別スロットへの誤適用や失敗時の上書きがないことを確認する
    void update() override
    {
        auto object = game_object();
        if (m_applied)
        {
            cue::script::require(object.clear_material_parameter(1, "Power"));
            return;
        }
        auto target = game_object_ref();
        target.set_material_float(1, "Power", 0.75f);
        target.set_material_vector(1, "Offset", cue::math::float2{0.1f, 0.2f});
        target.set_material_vector(1, "RGB", cue::math::float3{1, 2, 3});
        target.set_material_color(1, "Tint", {0, 1, 1, 1});
        if (object.set_material_float(-1, "Power", 0).has_value() ||
            object.set_material_float(2, "Power", 0).has_value() ||
            object.set_material_float(1, "Missing", 0).has_value() ||
            object.set_material_vector(1, "Power", cue::math::float2{}).has_value() ||
            object.set_material_float(1, "Power", std::numeric_limits<float>::infinity()).has_value() ||
            object.clear_material_parameter(1, "Missing").has_value())
        {
            target.clear_material_parameter(1, "Power");
        }
        m_applied = true;
    }

  private:
    bool m_applied = false;
};

/// @brief 2 Slot で同一材質を共有し、値と解除が Slot 1 に限定されることを検査する
int test_material_parameters()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto module = ScriptModule::create({make_script_registration<DriveMaterial>("test.glow", "Glow", 1, {})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    auto script = assignment();
    script.typeId = "test.glow";
    ModelAsset model;
    model.assetId = "f96eb2ab-01ef-4bab-ae29-75c51924cc47";
    model.materialSlots = {{k_firstScriptId, "One", k_objectId}, {k_secondScriptId, "Two", k_objectId}};
    MaterialProgram program;
    program.count = 4;
    program.parameters = {{"Power", 1, 0}, {"Offset", 2, 1}, {"RGB", 3, 2}, {"Tint", 4, 3}};
    ScriptSceneServices services;
    services.modelDefinition = [&](auto a_id) { return a_id == model.assetId ? &model : nullptr; };
    services.materialProgram = [&](auto a_id) { return a_id == k_objectId ? &program : nullptr; };
    auto prepared = prepare({script}, {}, nullptr, {}, services);
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    auto mesh = world.add_component<MeshRendererComponent>(fixture.entity);
    CUE_RUNTIME_SCRIPT_CHECK(mesh.has_value() && (*mesh.try_value())->set_mesh_id(model.assetId).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value() && world.update(16ms).has_value());
    const auto &values = (*mesh.try_value())->material_parameters();
    CUE_RUNTIME_SCRIPT_CHECK(
        values.size() == 4 && values.front().value[3] == 0.75f &&
        std::ranges::all_of(values, [](const auto &a_entry) { return a_entry.slotId == k_secondScriptId; }));
    CUE_RUNTIME_SCRIPT_CHECK(world.update(16ms).has_value() && values.size() == 3 && values[0].value[1] == 0.2f);
    CUE_RUNTIME_SCRIPT_CHECK((*mesh.try_value())->set_live_slot(k_secondScriptId, k_objectId).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(values.size() == 3);
    CUE_RUNTIME_SCRIPT_CHECK((*mesh.try_value())->set_live_slot(k_secondScriptId, k_firstScriptId).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(values.empty() && world.shutdown().has_value());
    return 0;
}

class DriveAnimation final : public cue::Behaviour
{
  public:
    /// @brief 変換した C# と同じ入口で値を渡し、不正な書き込みで有効値を失わないことも調べる
    void update() override
    {
        if (m_hasTriggered)
        {
            reset_animation_trigger("Jump");
            return;
        }
        set_animation_float("Forward", -0.25f);
        set_animation_int("Weapon", 2147483647);
        set_animation_bool("Running", true);
        set_animation_trigger("Jump");
        m_hasTriggered = true;
        const auto object = game_object();
        if (object.set_animation_parameter("Forward", CUE_SCRIPT_ANIMATION_FLOAT,
                                           std::numeric_limits<double>::infinity()).has_value() ||
            object.set_animation_parameter("Weapon", CUE_SCRIPT_ANIMATION_INT, 1.5).has_value() ||
            object.set_animation_parameter("Running", CUE_SCRIPT_ANIMATION_BOOL, 2.0).has_value() ||
            object.set_animation_parameter("Jump", CUE_SCRIPT_ANIMATION_BOOL, 0.0).has_value() ||
            object.set_animation_parameter("Unknown", CUE_SCRIPT_ANIMATION_TRIGGER, 1.0).has_value())
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Fixture.invalid_parameter_accepted"};
        }
    }

  private:
    bool m_hasTriggered = false;
};

/// @brief 同じ Controller を二つの Mesh に割り当て、片方だけ Script から変更する
int test_animation_controller_inputs()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto module = ScriptModule::create({make_script_registration<DriveAnimation>("test.drive", "Drive", 1, {})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    auto script = assignment();
    script.typeId = "test.drive";
    auto prepared = prepare({script});
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    auto other = world.create_entity(fixture.instance, "59b9559f-4b65-458d-9cde-00a57296e077", "Other");
    CUE_RUNTIME_SCRIPT_CHECK(other.has_value());
    auto controller = std::make_shared<AnimationController>();
    controller->id = "64a983aa-18a1-4da6-9d8e-0cfc12f51201";
    controller->name = "Test";
    controller->states = {{"Idle"}};
    controller->parameters = {{"Forward", AnimationParameterKind::Float}, {"Weapon", AnimationParameterKind::Int},
                              {"Running", AnimationParameterKind::Bool}, {"Jump", AnimationParameterKind::Trigger}};
    for (const auto entity : {fixture.entity, *other.try_value()})
    {
        auto mesh = world.add_component<MeshRendererComponent>(entity);
        CUE_RUNTIME_SCRIPT_CHECK(mesh.has_value());
        CUE_RUNTIME_SCRIPT_CHECK((*mesh.try_value())->set_mesh_id("f96eb2ab-01ef-4bab-ae29-75c51924cc47").has_value());
        CUE_RUNTIME_SCRIPT_CHECK((*mesh.try_value())->configure_controller(controller).has_value());
    }
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value() && world.update(16ms).has_value());
    const auto parameter = [&](EntityHandle a_entity, std::size_t a_index)
    {
        const auto mesh = world.get_component<MeshRendererComponent>(a_entity);
        return mesh.has_value() ? (*mesh.try_value())->animation_parameter(a_index) : std::nullopt;
    };
    const std::array expected{-0.25, 2147483647.0, 1.0, 1.0};
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        CUE_RUNTIME_SCRIPT_CHECK(parameter(fixture.entity, i) == expected[i]);
        CUE_RUNTIME_SCRIPT_CHECK(parameter(*other.try_value(), i) == 0.0);
    }
    CUE_RUNTIME_SCRIPT_CHECK(world.update(16ms).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(parameter(fixture.entity, 3) == 0.0 && parameter(fixture.entity, 2) == 1.0);
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    return 0;
}

class PlaySound final : public cue::Behaviour
{
  public:
    /// @brief 実行中の Mixer に初期設定を渡す
    void start() override
    {
        set_audio_volume(cue::ScriptAudioBus::Bgm, 0.25f);
    }

    /// @brief 同じ音源の連続再生が別の要求として届くことを確認する
    void update() override
    {
        play_sound(clip, 0.5f);
        play_sound(clip);
    }

    cue::AudioRef clip;
};

/// @brief Inspector の永続値、音声要求、処理失敗を Script ABI 経由で検証する
int test_audio_api()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto module = ScriptModule::create({make_script_registration<PlaySound>(
        "test.audio", "Play Sound", 1, {bind_script_property("clip", "Clip", &PlaySound::clip, AudioRef{})})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    const auto inspected = RuntimeGameModule::from_static(entry);
    CUE_RUNTIME_SCRIPT_CHECK(inspected.has_value());
    const auto &property = inspected.try_value()->get()->types()[0].properties[0];
    CUE_RUNTIME_SCRIPT_CHECK(property.kind == ScriptPropertyKind::Asset && property.assetKind == ScriptAssetKind::Audio);

    constexpr std::string_view k_clipId = "f96eb2ab-01ef-4bab-ae29-75c51924cc47";
    auto script = assignment();
    script.typeId = "test.audio";
    ScriptPropertyValue clip;
    clip.propertyId = "clip";
    clip.kind = ScriptPropertyKind::Asset;
    clip.text = k_clipId;
    script.properties = {clip};

    ScriptAudioServices audio;
    std::vector<std::pair<ScriptAudioBus, float>> volumes;
    std::vector<std::pair<std::string, float>> sounds;
    audio.setVolume = [&](ScriptAudioBus a_bus, float a_volume)
    {
        volumes.emplace_back(a_bus, a_volume);
        return Result<void>::success();
    };
    audio.playSound = [&](std::string_view a_id, float a_gain)
    {
        sounds.emplace_back(a_id, a_gain);
        return Result<void>::success();
    };
    {
        auto prepared = prepare({script}, {}, nullptr, {}, {}, audio);
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        CUE_RUNTIME_SCRIPT_CHECK(fixture.world->initialize().has_value());
        CUE_RUNTIME_SCRIPT_CHECK(volumes == std::vector<std::pair<ScriptAudioBus, float>>{{ScriptAudioBus::Bgm, 0.25f}});
        CUE_RUNTIME_SCRIPT_CHECK(sounds.empty() && fixture.world->update(1ms).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(sounds == std::vector<std::pair<std::string, float>>{
            {std::string(k_clipId), 0.5f}, {std::string(k_clipId), 1.0f}});
        CUE_RUNTIME_SCRIPT_CHECK(fixture.world->shutdown().has_value());
    }

    audio.playSound = [](std::string_view, float)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "Audio.fixture_failure"});
    };
    auto prepared = prepare({script}, {}, nullptr, {}, {}, audio);
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->initialize().has_value());
    const auto failure = fixture.world->update(1ms);
    CUE_RUNTIME_SCRIPT_CHECK(!failure.has_value() && failure.try_error()->operation == "Script:Audio.fixture_failure");
    const auto stopped = fixture.world->shutdown();
    CUE_RUNTIME_SCRIPT_CHECK(!stopped.has_value() && stopped.try_error()->operation == failure.try_error()->operation);
    return 0;
}

/// @brief 型 / Schema の不一致を全 Script の開始前に検出し、部分開始と更新例外を回収する
int test_failures()
{
    using namespace cue;
    using namespace std::chrono_literals;
    for (const bool missingType : {true, false})
    {
        CUE_RUNTIME_SCRIPT_CHECK(reset_module());
        auto invalid = assignment(k_secondScriptId);
        if (missingType)
            invalid.typeId = "test.missing";
        else
            invalid.schemaVersion = 2;
        invalid.isEnabled = false;
        auto prepared = prepare({assignment(), invalid});
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        CUE_RUNTIME_SCRIPT_CHECK(!fixture.world->initialize().has_value());
        CUE_RUNTIME_SCRIPT_CHECK(g_counters.created == 0 && g_counters.started == 0);
        auto stopped = fixture.world->shutdown();
        CUE_RUNTIME_SCRIPT_CHECK(!stopped.has_value() && g_counters.destroyed == 0);
    }
    {
        CUE_RUNTIME_SCRIPT_CHECK(reset_module());
        // 先行 Instance は開始済み、後続 Instance は start の途中で失敗した状態から回収する
        auto prepared = prepare({assignment(), assignment(k_secondScriptId)});
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        g_counters.failAtStart = 2;
        const auto started = fixture.world->initialize();
        CUE_RUNTIME_SCRIPT_CHECK(!started.has_value() && started.try_error()->operation == "Script:Move.partial_start" &&
                                 g_counters.started == 2);
        CUE_RUNTIME_SCRIPT_CHECK(!fixture.world->update(1s).has_value() && g_counters.updated == 0);
        auto stopped = fixture.world->shutdown();
        CUE_RUNTIME_SCRIPT_CHECK(!stopped.has_value() && stopped.try_error()->operation == started.try_error()->operation &&
                                 g_counters.stopped == 2 && g_counters.destroyed == 2);
        auto repeated = fixture.world->shutdown();
        CUE_RUNTIME_SCRIPT_CHECK(!repeated.has_value() &&
                                 repeated.try_error()->operation == started.try_error()->operation &&
                                 g_counters.stopped == 2 && g_counters.destroyed == 2);
    }
    {
        CUE_RUNTIME_SCRIPT_CHECK(reset_module());
        auto prepared = prepare({assignment()});
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        CUE_RUNTIME_SCRIPT_CHECK(fixture.world->initialize().has_value());
        g_counters.shouldThrowUpdate = true;
        auto failed = fixture.world->update(1s);
        CUE_RUNTIME_SCRIPT_CHECK(!failed.has_value() && failed.try_error()->category == ErrorCategory::Fatal &&
                                 failed.try_error()->operation == "Script:Script.unhandled_exception");
        CUE_RUNTIME_SCRIPT_CHECK(!fixture.world->update(1s).has_value() && g_counters.updated == 1);
        auto stopped = fixture.world->shutdown();
        CUE_RUNTIME_SCRIPT_CHECK(!stopped.has_value() && stopped.try_error()->operation == failed.try_error()->operation &&
                                 g_counters.stopped == 1 && g_counters.destroyed == 1);
    }
    return 0;
}

/// @brief Dynamic 登録でロード参照の所有・解放と Process 終了までの保持を追跡する
class TestModuleLibrary final : public cue::IGameModuleLibrary
{
  public:
    /// @brief 解放された参照数を呼出側へ記録する
    explicit TestModuleLibrary(int &a_unloads) noexcept : m_unloads(a_unloads)
    {
    }

    /// @brief 保持要求がなければロード参照を解放する
    ~TestModuleLibrary() override
    {
        if (!m_isRetained)
            ++m_unloads;
    }

    /// @brief 実 DLL と同じく Process 終了まで参照を保持する
    void retain_until_process_exit() noexcept override
    {
        m_isRetained = true;
    }

  private:
    int &m_unloads;
    bool m_isRetained = false;
};

/// @brief Static / Dynamic の構成検証と Dynamic のロード参照寿命を確認する
int test_configurations()
{
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    CueScriptModuleApi native{};
    CUE_RUNTIME_SCRIPT_CHECK(g_module->get_api(CUE_SCRIPT_ABI_VERSION, native).code == 0);
    CUE_RUNTIME_SCRIPT_CHECK(
        cue::is_valid_script_configuration(static_cast<cue::ScriptConfiguration>(native.configuration)));
    for (const auto configuration : {0u, 1u, 2u, 3u, 4u})
    {
        g_configurationOverride = configuration;
        auto checked = cue::RuntimeGameModule::from_static(entry);
        CUE_RUNTIME_SCRIPT_CHECK(checked.has_value() == (configuration == native.configuration));
        if (!checked.has_value())
            CUE_RUNTIME_SCRIPT_CHECK(checked.try_error()->operation == "GameModule.abi_mismatch");
    }
    g_configurationOverride.reset();
    int unloads = 0;
    for (const auto invalid : {0u, 4u})
    {
        auto rejected = cue::RuntimeGameModule::from_dynamic(
            entry, std::make_unique<TestModuleLibrary>(unloads), static_cast<cue::ScriptConfiguration>(invalid));
        CUE_RUNTIME_SCRIPT_CHECK(!rejected.has_value() &&
                                 rejected.try_error()->operation == "GameModule.configuration");
    }
    CUE_RUNTIME_SCRIPT_CHECK(unloads == 2);
    auto missing = cue::RuntimeGameModule::from_dynamic(nullptr, std::make_unique<TestModuleLibrary>(unloads));
    CUE_RUNTIME_SCRIPT_CHECK(!missing.has_value() && missing.try_error()->operation == "GameModule.entry_missing");
    CUE_RUNTIME_SCRIPT_CHECK(unloads == 3);
    for (const bool isRetained : {false, true})
    {
        auto loaded = cue::RuntimeGameModule::from_dynamic(entry, std::make_unique<TestModuleLibrary>(unloads));
        CUE_RUNTIME_SCRIPT_CHECK(loaded.has_value() && unloads == (isRetained ? 4 : 3));
        if (isRetained)
            (*loaded.try_value())->retain_until_process_exit();
    }
    CUE_RUNTIME_SCRIPT_CHECK(unloads == 4);
    return 0;
}

/// @brief 正常な Module Table の一項目だけを変更し、Loader の拒否条件を個別に検証する
template <auto a_member, auto a_invalid>
CueScriptStatus CUE_SCRIPT_CALL invalid_module_table(std::uint32_t a_version, CueScriptModuleApi *a_api) noexcept
{
    const auto status = entry(a_version, a_api);
    if (status.code == 0)
    {
        a_api->*a_member = a_invalid;
    }
    return status;
}

/// @brief ABI 6 の Access だけを不正値にし、残りは正常な Metadata を返す
template <auto a_member>
CueScriptStatus CUE_SCRIPT_CALL invalid_property_access(void *a_context, std::uint32_t a_type, std::uint32_t a_index,
                                                        CueScriptPropertyInfo *a_output) noexcept
{
    CueScriptModuleApi api{};
    const auto queried = g_module->get_api(CUE_SCRIPT_ABI_VERSION, api);
    if (queried.code != 0)
    {
        return queried;
    }
    const auto status = api.property_info(a_context, a_type, a_index, a_output);
    if (status.code == 0)
    {
        a_output->*a_member = 2;
    }
    return status;
}

/// @brief ABI の版・サイズ・必須関数に問題がある DLL は登録せずロード参照を手放す
int test_invalid_module_tables()
{
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    const CueScriptGetModuleFunction invalidEntries[]{
        invalid_module_table<&CueScriptModuleApi::abiVersion, CUE_SCRIPT_ABI_VERSION + 1>,
        invalid_module_table<&CueScriptModuleApi::structSize, sizeof(CueScriptModuleApi) - 1>,
        invalid_module_table<&CueScriptModuleApi::structSize, sizeof(CueScriptModuleApi) + 1>,
        invalid_module_table<&CueScriptModuleApi::pointerSize, sizeof(void *) == 8 ? 4u : 8u>,
        invalid_module_table<&CueScriptModuleApi::context, nullptr>,
        invalid_module_table<&CueScriptModuleApi::start, nullptr>,
        invalid_module_table<&CueScriptModuleApi::update, nullptr>,
        invalid_module_table<&CueScriptModuleApi::enable, nullptr>,
        invalid_module_table<&CueScriptModuleApi::disable, nullptr>,
        invalid_module_table<&CueScriptModuleApi::collision, nullptr>,
        invalid_module_table<&CueScriptModuleApi::begin_update, nullptr>,
        invalid_module_table<&CueScriptModuleApi::effect_event, nullptr>,
        invalid_module_table<&CueScriptModuleApi::timeline_event, nullptr>,
        invalid_module_table<&CueScriptModuleApi::callback_mask, nullptr>,
        invalid_module_table<&CueScriptModuleApi::phase, nullptr>,
        invalid_module_table<&CueScriptModuleApi::destroy, nullptr>};
    int unloads = 0;
    int attempted = 0;
    for (const auto candidate : invalidEntries)
    {
        ++attempted;
        const auto rejected = cue::RuntimeGameModule::from_dynamic(candidate, std::make_unique<TestModuleLibrary>(unloads));
        CUE_RUNTIME_SCRIPT_CHECK(!rejected.has_value() && rejected.try_error()->operation == "GameModule.abi_mismatch" &&
                                 unloads == attempted);
    }
    const CueScriptGetModuleFunction invalidAccessEntries[]{
        invalid_module_table<&CueScriptModuleApi::property_info,
                             invalid_property_access<&CueScriptPropertyInfo::isEditable>>,
        invalid_module_table<&CueScriptModuleApi::property_info,
                             invalid_property_access<&CueScriptPropertyInfo::isPersistent>>};
    for (const auto candidate : invalidAccessEntries)
    {
        ++attempted;
        const auto rejected = cue::RuntimeGameModule::from_dynamic(candidate, std::make_unique<TestModuleLibrary>(unloads));
        CUE_RUNTIME_SCRIPT_CHECK(!rejected.has_value() && rejected.try_error()->operation == "GameModule.property_access" &&
                                 unloads == attempted);
    }
    return 0;
}

/// @brief 版の拒否とは異なる初期化失敗を同じ Status code で返す
CueScriptStatus CUE_SCRIPT_CALL failed_registration(std::uint32_t a_version, CueScriptModuleApi *) noexcept
{
    g_lastAbiRequest = a_version;
    ++g_abiRequests;
    CueScriptStatus failure{};
    failure.code = 1;
    std::ranges::copy("Fixture.registration_failed", failure.message);
    return failure;
}

/// @brief 旧版への再試行を明示的な版の拒否と対応範囲に限る
int test_abi_negotiation()
{
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    const auto failed = cue::RuntimeGameModule::from_static(failed_registration);
    CUE_RUNTIME_SCRIPT_CHECK(!failed.has_value() &&
                             failed.try_error()->operation == "GameModule:Fixture.registration_failed" &&
                             g_abiRequests == 1 && g_lastAbiRequest == CUE_SCRIPT_ABI_VERSION);

    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    g_legacyAbi = 1;
    const auto unsupported = cue::RuntimeGameModule::from_static(entry);
    CUE_RUNTIME_SCRIPT_CHECK(!unsupported.has_value() &&
                             unsupported.try_error()->operation == "GameModule:ScriptModule.abi_version" &&
                             g_abiRequests == CUE_SCRIPT_ABI_VERSION - CUE_SCRIPT_ABI_VERSION_2 + 1 &&
                             g_lastAbiRequest == CUE_SCRIPT_ABI_VERSION_2);
    return 0;
}

/// @brief 版 40〜2 の Metadata と Engine API の範囲を守り、版ごとの入口で有効・無効を通知する
int test_legacy_api_prefix()
{
    using namespace std::chrono_literals;
    for (const auto version :
         {CUE_SCRIPT_ABI_VERSION_40, CUE_SCRIPT_ABI_VERSION_39, CUE_SCRIPT_ABI_VERSION_38, CUE_SCRIPT_ABI_VERSION_37,
          CUE_SCRIPT_ABI_VERSION_36, CUE_SCRIPT_ABI_VERSION_35,
          CUE_SCRIPT_ABI_VERSION_34,
          CUE_SCRIPT_ABI_VERSION_33,
          CUE_SCRIPT_ABI_VERSION_32,
          CUE_SCRIPT_ABI_VERSION_31, CUE_SCRIPT_ABI_VERSION_30, CUE_SCRIPT_ABI_VERSION_29, CUE_SCRIPT_ABI_VERSION_28,
          CUE_SCRIPT_ABI_VERSION_27, CUE_SCRIPT_ABI_VERSION_26, CUE_SCRIPT_ABI_VERSION_25, CUE_SCRIPT_ABI_VERSION_24,
          CUE_SCRIPT_ABI_VERSION_23, CUE_SCRIPT_ABI_VERSION_22, CUE_SCRIPT_ABI_VERSION_21, CUE_SCRIPT_ABI_VERSION_20,
          CUE_SCRIPT_ABI_VERSION_19, CUE_SCRIPT_ABI_VERSION_18, CUE_SCRIPT_ABI_VERSION_17, CUE_SCRIPT_ABI_VERSION_16,
          CUE_SCRIPT_ABI_VERSION_15, CUE_SCRIPT_ABI_VERSION_14, CUE_SCRIPT_ABI_VERSION_13, CUE_SCRIPT_ABI_VERSION_12,
          CUE_SCRIPT_ABI_VERSION_11, CUE_SCRIPT_ABI_VERSION_10, CUE_SCRIPT_ABI_VERSION_9,  CUE_SCRIPT_ABI_VERSION_8,
          CUE_SCRIPT_ABI_VERSION_7,  CUE_SCRIPT_ABI_VERSION_6,  CUE_SCRIPT_ABI_VERSION_5,  CUE_SCRIPT_ABI_VERSION_4,
          CUE_SCRIPT_ABI_VERSION_3,  CUE_SCRIPT_ABI_VERSION_2})
    {
        CUE_RUNTIME_SCRIPT_CHECK(reset_module());
        g_legacyAbi = version;
        auto loaded = cue::RuntimeGameModule::from_static(entry);
        CUE_RUNTIME_SCRIPT_CHECK(loaded.has_value() && (*loaded.try_value())->types()[0].properties[0].can_edit());
        CUE_RUNTIME_SCRIPT_CHECK(g_lastAbiRequest == version && g_abiRequests == CUE_SCRIPT_ABI_VERSION - version + 1);
        auto fixture = prepare({assignment()});
        CUE_RUNTIME_SCRIPT_CHECK(fixture.has_value());
        auto &world = *fixture.try_value()->world;
        CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value() && g_checkedLegacyPrefix);
        CUE_RUNTIME_SCRIPT_CHECK(g_legacyEnabled == 1 && g_legacyDisabled == 0);
        const auto target = fixture.try_value()->entity;
        CUE_RUNTIME_SCRIPT_CHECK(world.set_active(target, false).has_value() && world.update(1ms).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(g_legacyEnabled == 1 && g_legacyDisabled == 1);
        CUE_RUNTIME_SCRIPT_CHECK(world.set_active(target, true).has_value() && world.update(1ms).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(g_legacyEnabled == 2 && g_legacyDisabled == 1);
        CUE_RUNTIME_SCRIPT_CHECK(g_legacyFixedUpdates == (version >= CUE_SCRIPT_ABI_VERSION_29 ? 1u : 0u));
        CUE_RUNTIME_SCRIPT_CHECK(g_legacySetActiveCalls == (version >= CUE_SCRIPT_ABI_VERSION_11 ? 0u : 3u));
        CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    }
    g_legacyAbi = 0;
    return 0;
}

class ReadGameInput final : public cue::Behaviour
{
  public:
    /// @brief 起動 Callback に最初の更新の入力を渡さないことを確認する
    void start() override
    {
        const auto state = input();
        if (!state.has_value() || state.try_value()->isCaptured || input_axis("Horizontal") != 0.0f)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Test.start_input"};
        }
    }

    /// @brief 読み取りは入力を消費せず、同じ更新中の値が全 Script で共有される
    void update() override
    {
        const auto first = input();
        const auto second = input();
        if (!first.has_value() || !second.has_value() || first.try_value()->keys != second.try_value()->keys)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Test.input_consumed"};
        }
        if (try_input_action("Unassigned").has_value())
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Test.unassigned_input"};
        }
        const auto &inputFrame = *first.try_value();
        if (!inputFrame.isCaptured &&
            (!inputFrame.didReset || inputFrame.hasPointer || inputFrame.hasPointerPress ||
             inputFrame.pointerX != 0.0f || inputFrame.pointerY != 0.0f ||
             inputFrame.pointerPressX != 0.0f || inputFrame.pointerPressY != 0.0f))
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Test.input_focus_reset"};
        }
        if (first.try_value()->is_down(cue::GameKey::D) && input_axis("Horizontal") == 1.0f)
        {
            transform.position.x += 1.0f;
        }
        const auto &pad = first.try_value()->gamepads[2];
        if (pad.isConnected && pad.axes[0] == -0.25f && input_axis("ControllerX") == pad.axes[0] &&
            (pad.buttons[static_cast<std::size_t>(cue::GamepadControlCode::R2)] & cue::k_inputPressed) != 0)
        {
            transform.position.z = 1.0f;
        }
        if (input_button_pressed("Space") && input_button_released("Space") &&
            first.try_value()->was_pressed(cue::GameMouseButton::Left))
        {
            const auto pointer = input_vector("Pointer");
            const auto &frame = *first.try_value();
            if (!frame.hasPointer || !frame.hasPointerPress || frame.pointerX != 0.75f ||
                frame.pointerY != 0.5f || frame.pointerPressX != 0.25f || frame.pointerPressY != 0.125f)
            {
                throw cue::Error{cue::ErrorCategory::InvalidState, "Test.input_pointer"};
            }
            transform.position.y = pointer.x + pointer.y;
            rebind_input("Space", 0, cue::GameKey::Enter);
            if (input_button_pressed("Space"))
            {
                throw cue::Error{cue::ErrorCategory::InvalidState, "Test.rebound_input"};
            }
        }
    }
};

/// @brief 実 World の Script Callback に固定幅 ABI を通して入力値を渡す
int test_input_callback()
{
    using namespace cue;
    using namespace std::chrono_literals;
    auto module = ScriptModule::create({make_script_registration<ReadGameInput>({"test.input", "Input", 1, {}})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    auto script = assignment();
    script.typeId = "test.input";
    script.properties.clear();
    InputActionMap actions;
    CUE_RUNTIME_SCRIPT_CHECK(actions.set_bindings("Horizontal", {{GameKey::A, {-1.0f, 0.0f}}, {GameKey::D}}).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(actions.set_bindings("Space", {{GameKey::Space}}).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(actions.set_bindings("Pointer", {{GameMouseAxis::DeltaX, {0.5f, 0.0f}},
                                                              {GameMouseAxis::WheelY, {0.0f, 1.0f}}}).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(actions.set_bindings("ControllerX",
        {{GamepadBinding{2, GamepadControlCode::LeftX}}}).has_value());
    auto prepared = prepare({script}, {}, nullptr, std::move(actions));
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    GameInputState input;
    input.set_captured(true);
    (void)input.take_frame();
    input.set_pointer(0.25f, 0.125f);
    input.set_key(GameKey::D, true);
    input.set_key(GameKey::Space, true);
    input.set_key(GameKey::Space, false);
    input.set_button(GameMouseButton::Left, true);
    input.set_pointer(0.75f, 0.5f);
    input.add_motion(3, 0);
    input.add_wheel(0, 120);
    input.set_gamepad(2, true, 1u << static_cast<unsigned>(GamepadControlCode::R2), {-0.25f, 0, 0, 0, 0, 1});
    fixture.scripts->set_input_frame(input.take_frame());
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->initialize().has_value() && fixture.world->update(1ms).has_value());
    auto transform = fixture.world->get_component<TransformComponent>(fixture.entity);
    CUE_RUNTIME_SCRIPT_CHECK(transform.has_value() && (*transform.try_value())->local().position.x == 1.0f &&
                             (*transform.try_value())->local().position.y == 2.5f &&
                             (*transform.try_value())->local().position.z == 1.0f);
    input.set_captured(false);
    fixture.scripts->set_input_frame(input.take_frame());
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->update(1ms).has_value() &&
                             (*transform.try_value())->local().position.x == 1.0f);
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->shutdown().has_value());
    return 0;
}

unsigned g_received = 0;
constexpr const char *k_otherPulseId = "720c8d4f-2060-406d-9562-621e2f52d3aa";
constexpr std::string_view k_probeMeshId = "4ba0fe97-cc36-41f5-93d7-27073cb57b34";

class PulseSource final : public cue::Behaviour
{
  public:
    CUE_SCRIPT_API(PulseSource, CUE_SCRIPT_METHOD(configure) CUE_SCRIPT_METHOD(set_value) CUE_SCRIPT_METHOD(read_value)
                                   CUE_SCRIPT_METHOD(checked_value) CUE_SCRIPT_METHOD(set_speed))

    cue::ScriptEvent<unsigned> pulse;
    unsigned value = 1;

    /// @brief 設定を別 Script から直接受け取り、購読者へ通知する
    void update() override
    {
        pulse.publish(value);
        transform.position.z += 1.0f;
    }

    /// @brief 同期呼出が対象 Entity に切り替わっていることを位置の変更で観測する
    cue::Result<void> configure(unsigned a_value, float a_offset)
    {
        value = a_value;
        return transform.position.x.add(a_offset);
    }

    /// @brief 省略引数を使う void の公開関数を確認する
    void set_value(unsigned a_value = 2)
    {
        value = a_value;
    }

    /// @brief 同名の Overload が所有値を消費できることを確認する
    void set_value(std::unique_ptr<unsigned> a_value)
    {
        value = *a_value;
    }

    /// @brief const 関数の所有値を Result へ包むことを確認する
    [[nodiscard]] unsigned read_value() const
    {
        return value;
    }

    /// @brief Result の値と失敗をそのまま呼出元へ返す
    [[nodiscard]] cue::Result<unsigned> checked_value(bool a_shouldFail = false) const
    {
        if (a_shouldFail)
            return cue::Result<unsigned>::failure({cue::ErrorCategory::InvalidArgument, "PulseSource.value"});
        return cue::Result<unsigned>::success(value);
    }

    /// @brief 暗黙書き込みの失敗を void 関数からも呼出元へ伝える
    void set_speed(float a_offset)
    {
        using namespace std::chrono_literals;
        if (delta_time() != 1ms)
            throw std::runtime_error("PulseSource callback time was not inherited");
        transform.position.x += a_offset;
    }
};

static_assert(std::same_as<decltype(std::declval<cue::GameObject::ScriptReference<PulseSource> &>().set_value()),
                           void>);
static_assert(std::same_as<decltype(std::declval<cue::GameObject::ScriptReference<PulseSource> &>().checked_value()),
                           unsigned>);
static_assert(!std::is_copy_constructible_v<
              PulseSource::_cueScriptApi<cue::GameObject::ScriptReference<PulseSource>>>);

class PulseReceiver final : public cue::Behaviour
{
  public:
    CUE_SCRIPT_API(PulseReceiver)

    /// @brief 有効化のたびに購読を作る。Callback の借用値は外へ出さない
    void on_enable() override
    {
        auto cube = find_by_name("Cube");
        if (!cube.has_value())
        {
            throw *cube.try_error();
        }
        auto connected = cube.try_value()->with_script<PulseSource>([this](PulseSource &a_source)
        {
            return a_source.pulse.subscribe(*this, [this](const unsigned &a_value)
            {
                using namespace std::chrono_literals;
                if (delta_time() != 1ms || std::abs(delta_time_seconds() - 0.001f) > 1e-8f)
                {
                    return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "PulseReceiver.delta"});
                }
                g_received += a_value;
                return transform.position.y.add(static_cast<float>(a_value));
            });
        }, k_firstScriptId);
        if (!connected.has_value())
        {
            throw *connected.try_error();
        }
    }

    /// @brief 型付き Component と対象の GameObject を最初の更新で一度だけ確認する
    void update() override
    {
        if (m_checkedApi)
        {
            return;
        }
        m_checkedApi = true;
        auto missing = find_script_by_name<PulseSource>("Missing");
        auto wrongType = find_script_by_name<PulseSource>("Receiver");
        const auto ambiguous = find_script_by_name<PulseSource>("Cube");
        const auto disabled = find_script_by_name<PulseSource>("Cube", k_otherPulseId);
        if (ambiguous || !ambiguous.try_error() || ambiguous.try_error()->operation != "Script.lookup.ambiguous" ||
            disabled || !disabled.try_error() || disabled.try_error()->operation != "Script.lookup.inactive_or_missing")
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "PulseReceiver.lookup_instance"};
        }
        auto lookupFailure = missing.call(&PulseSource::configure, 2u, 4.0f);
        if (missing || wrongType || !missing.try_error() || !wrongType.try_error() || lookupFailure.has_value() ||
            lookupFailure.try_error()->operation != missing.try_error()->operation)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "PulseReceiver.lookup"};
        }
        if (auto source = find_script_by_name<PulseSource>("Cube", k_firstScriptId))
        {
            const auto nullMethod = static_cast<decltype(&PulseSource::configure)>(nullptr);
            auto rejected = source.call(nullMethod, 2u, 4.0f);
            if (rejected.has_value() || rejected.try_error()->operation != "ScriptReference.call.method")
            {
                throw cue::Error{cue::ErrorCategory::InvalidState, "PulseReceiver.null_method"};
            }
            source.configure(2u, 0.0f);
            auto owned = std::make_unique<unsigned>(3);
            bool rejectedMissing = false;
            try
            {
                missing.set_value(std::move(owned));
            }
            catch (const cue::Error &error)
            {
                rejectedMissing = error.operation == missing.try_error()->operation;
            }
            if (!rejectedMissing || !owned)
            {
                throw cue::Error{cue::ErrorCategory::InvalidState, "PulseReceiver.argument_lifetime"};
            }
            source.set_value(std::move(owned));
            if (owned || source.read_value() != 3)
            {
                throw cue::Error{cue::ErrorCategory::InvalidState, "PulseReceiver.overload"};
            }
            source.set_value();
            auto rejectedValue = source.call(&PulseSource::checked_value, true);
            if (source.checked_value() != 2 || rejectedValue.has_value() ||
                rejectedValue.try_error()->operation != "PulseSource.value")
            {
                throw cue::Error{cue::ErrorCategory::InvalidState, "PulseReceiver.return_value"};
            }
            source.set_speed(4.0f);
            bool rejectedWrite = false;
            try
            {
                source.set_speed(std::numeric_limits<float>::infinity());
            }
            catch (const cue::Error &error)
            {
                rejectedWrite = error.operation == "Math.Transform.to_matrix.non_finite";
            }
            if (!rejectedWrite)
            {
                throw cue::Error{cue::ErrorCategory::InvalidState, "PulseReceiver.implicit_failure"};
            }
        }
        else
        {
            throw *source.try_error();
        }
        auto cube = find_by_name("Cube");
        if (!cube.has_value())
        {
            throw *cube.try_error();
        }
        // 対象 Script の失敗後も呼出元へ戻り、自己と別 Entity の値をそれぞれ読める
        const auto selfPose = get_component<cue::math::floatTransform>();
        const auto targetPose = cube.try_value()->get_component<cue::math::floatTransform>();
        const auto camera = get_component<cue::ScriptCamera>();
        const auto mesh = cube.try_value()->get_component<cue::ScriptMeshRenderer>();
        const auto missingCamera = cube.try_value()->get_component<cue::ScriptCamera>();
        const auto missingMesh = get_component<cue::ScriptMeshRenderer>();
        if (!selfPose.has_value() || selfPose.try_value()->position.x != 0.0f || !targetPose.has_value() ||
            targetPose.try_value()->position.x != 4.0f || !camera.has_value() ||
            camera.try_value()->verticalFovRadians != 0.75f || camera.try_value()->nearClip != 0.25f ||
            camera.try_value()->farClip != 500.0f || !mesh.has_value() || mesh.try_value()->assetId != k_probeMeshId ||
            missingCamera.has_value() || missingCamera.try_error()->operation != "World.component_missing" ||
            missingMesh.has_value() || missingMesh.try_error()->operation != "World.component_missing")
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "PulseReceiver.components"};
        }
        auto value = cube.try_value()->with_script<PulseSource>([](const PulseSource &a_source)
        {
            return a_source.value;
        }, k_firstScriptId);
        if (!value.has_value() || *value.try_value() != 2)
            throw cue::Error{cue::ErrorCategory::InvalidState, "PulseReceiver.value"};
    }

  private:
    bool m_checkedApi = false;
};

/// @brief 無効化時の配送停止と再有効化、購読者削除、型付き ABI の取得経路を確認する
int test_script_communication()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto module = ScriptModule::create({make_script_registration<PulseSource>({"test.pulse", "Pulse", 1, {}}),
                                        make_script_registration<PulseReceiver>({"test.receiver", "Receiver", 1, {}})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    g_received = 0;
    auto source = assignment(k_firstScriptId);
    source.typeId = "test.pulse";
    auto disabledSource = assignment(k_otherPulseId);
    disabledSource.typeId = source.typeId;
    disabledSource.isEnabled = false;
    auto receiver = assignment(k_secondScriptId);
    receiver.typeId = "test.receiver";
    auto prepared = prepare({source, disabledSource});
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    auto other = world.create_entity(fixture.instance, "3d01a77a-3859-4fc8-bca7-9fb6f05320aa", "Receiver");
    CUE_RUNTIME_SCRIPT_CHECK(other.has_value());
    auto camera = world.add_component<CameraComponent>(*other.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(camera.has_value() &&
                             (*camera.try_value())->set_projection({0.75f, 0.25f, 500.0f}).has_value());
    auto mesh = world.add_component<MeshRendererComponent>(fixture.entity);
    CUE_RUNTIME_SCRIPT_CHECK(mesh.has_value() && (*mesh.try_value())->set_mesh_id(k_probeMeshId).has_value());
    auto receiverTransform = world.add_component<TransformComponent>(*other.try_value());
    auto scripts = world.add_component<ScriptComponent>(*other.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(receiverTransform.has_value() && scripts.has_value());
    CUE_RUNTIME_SCRIPT_CHECK((*scripts.try_value())->set_scripts({receiver}).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value());
    const auto firstUpdate = world.update(1ms);
    if (const auto *error = firstUpdate.try_error())
    {
        std::fprintf(stderr, "Script communication first update: %s\n", error->operation.c_str());
    }
    CUE_RUNTIME_SCRIPT_CHECK(firstUpdate.has_value());
    const auto receivedBefore = g_received;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_received == receivedBefore + 2);
    auto sourceTransform = world.get_component<TransformComponent>(fixture.entity);
    CUE_RUNTIME_SCRIPT_CHECK(sourceTransform.has_value());
    const auto &sourcePosition = (*sourceTransform.try_value())->local().position;
    receiverTransform = world.get_component<TransformComponent>(*other.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(receiverTransform.has_value());
    const auto &receiverPosition = (*receiverTransform.try_value())->local().position;
    CUE_RUNTIME_SCRIPT_CHECK(sourcePosition.x == 4.0f && sourcePosition.y == 0.0f && sourcePosition.z == 2.0f);
    CUE_RUNTIME_SCRIPT_CHECK(receiverPosition.x == 0.0f && receiverPosition.y == static_cast<float>(g_received) &&
                             receiverPosition.z == 0.0f);
    const auto set_receiver = [&](std::vector<ScriptDescriptor> a_assignments)
    {
        auto current = world.get_component<ScriptComponent>(*other.try_value());
        return current.has_value() && (*current.try_value())->set_scripts(std::move(a_assignments)).has_value();
    };
    receiver.isEnabled = false;
    CUE_RUNTIME_SCRIPT_CHECK(set_receiver({receiver}));
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_received == receivedBefore + 2);
    receiver.isEnabled = true;
    CUE_RUNTIME_SCRIPT_CHECK(set_receiver({receiver}));
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_received == receivedBefore + 4);
    CUE_RUNTIME_SCRIPT_CHECK(set_receiver({}));
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_received == receivedBefore + 4);
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    return 0;
}

struct HookProbe final
{
    enum class ListenerChange
    {
        None,
        Disable,
        Destroy
    };

    std::string steps;
    std::weak_ptr<int> subscription;
    unsigned received = 0;
    ListenerChange listenerChange = ListenerChange::None;
    cue::ScriptEvent<int> *signal = nullptr;
    bool shouldReport = false;
    bool shouldFailEnable = false;
    bool shouldFailDisable = false;
};

HookProbe g_hooks;

class HookPublisher final : public cue::Behaviour
{
  public:
    CUE_SCRIPT_API(HookPublisher, CUE_SCRIPT_METHOD(subscribe))

    /// @brief 購読される前に発行者の開始を観測できるようにする
    void start() override { g_hooks.steps += 'p'; }
    /// @brief 発行者自身の有効化は購読者の後になる
    void on_enable() override { g_hooks.steps += 'P'; }
    /// @brief 最初の Update から通知を送る
    void update() override
    {
        g_hooks.steps += 'y';
        const auto change = std::exchange(g_hooks.listenerChange, HookProbe::ListenerChange::None);
        if (change != HookProbe::ListenerChange::None)
        {
            const auto listener = cue::script::require(find_by_name("Cube"));
            cue::script::require(change == HookProbe::ListenerChange::Disable ? listener.set_active(false)
                                                                             : listener.destroy());
        }
        m_event.publish(1);
        if (g_hooks.signal)
        {
            g_hooks.signal->publish(1);
        }
        if (g_hooks.shouldReport)
        {
            report(0, "published");
        }
    }
    /// @brief 発行側がまだ on_enable を迎えていなくても購読できる
    [[nodiscard]] cue::Result<void> subscribe(cue::Behaviour &a_subscriber,
                                               cue::ScriptEvent<int>::callbackType a_callback)
    {
        if (g_hooks.shouldReport)
        {
            report(0, "subscribe");
        }
        return m_event.subscribe(a_subscriber, std::move(a_callback));
    }

  private:
    cue::ScriptEvent<int> m_event;
};

class HookListener final : public cue::Behaviour
{
  public:
    /// @brief 購読処理より先に一度だけ開始したことを記録する
    void start() override { g_hooks.steps += 'l'; }
    /// @brief 配置順が後の発行者を取得し、有効期間に対応する購読を作る
    void on_enable() override
    {
        g_hooks.steps += 'L';
        const auto publisher = find_script_by_name<HookPublisher>("Publisher");
        auto capture = std::make_shared<int>(0);
        g_hooks.subscription = capture;
        publisher.subscribe(*this, [this, capture = std::move(capture)](const int &a_value)
        {
            *capture += a_value;
            g_hooks.received += static_cast<unsigned>(a_value);
            if (g_hooks.shouldReport)
            {
                report(0, "received");
            }
            return cue::Result<void>::success();
        });
        if (g_hooks.shouldFailEnable)
        {
            throw cue::Error{cue::ErrorCategory::InvalidArgument, "HookListener.enable"};
        }
    }
    /// @brief 購読が解放された後で、無効化 Callback が一度だけ実行される
    void on_disable() override
    {
        g_hooks.steps += 'D';
        if (!g_hooks.subscription.expired() || g_hooks.shouldFailDisable)
        {
            throw cue::Error{cue::ErrorCategory::InvalidArgument, "HookListener.disable"};
        }
    }
    /// @brief 有効化を終えた更新順を観測する
    void update() override { g_hooks.steps += 'x'; }
    /// @brief 無効化に続く終端回収を観測する
    [[nodiscard]] cue::Result<void> stop(cue::GameObject &) override
    {
        g_hooks.steps += 'S';
        return cue::Result<void>::success();
    }
};

struct PoolProbe final
{
    cue::ObjectPool *pool = nullptr;
    cue::ObjectLease lease;
    cue::ScriptSceneRequest request;
    std::vector<int> hp;
    std::uint32_t completions = 0;
    bool shouldReturn = false;
    bool returnInStart = false;
};

PoolProbe g_poolProbe;

class PoolEnemy final : public cue::Behaviour
{
  public:
    /// @brief 新しい貸出のたびに初期 HP で開始し、完了していない要求を一つ残す
    void start() override
    {
        g_poolProbe.request = load_scene_async({"next"}, [](cue::ScriptSceneInstance) { ++g_poolProbe.completions; });
        play_sound(cue::AudioRef{"f96eb2ab-01ef-4bab-ae29-75c51924cc47"});
        if (g_poolProbe.returnInStart)
        {
            cue::script::require(g_poolProbe.pool->release(g_poolProbe.lease));
        }
    }
    /// @brief 別の Scene から通知されたときも、音の所有者は購読した敵になる
    void on_enable() override
    {
        if (g_hooks.signal)
        {
            cue::script::require(g_hooks.signal->subscribe(*this, [this](const int &)
            {
                play_sound(cue::AudioRef{"f96eb2ab-01ef-4bab-ae29-75c51924cc47"});
                return cue::Result<void>::success();
            }));
        }
    }
    /// @brief 発行者が更新される前に同じ個体を返却する
    void update() override
    {
        g_poolProbe.hp.push_back(m_hp);
        m_hp -= 10;
        if (g_poolProbe.shouldReturn)
        {
            cue::script::require(g_poolProbe.pool->release(g_poolProbe.lease));
        }
    }

  private:
    int m_hp = 100;
};

/// @brief 実 Module の購読・非同期要求・単発音を貸出世代で分け、破棄順と二重停止を確認する
int test_pool_lifecycle()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    g_hooks = {};
    g_poolProbe = {};
    ScriptEvent<int> signal;
    auto module = ScriptModule::create(
        {make_script_registration<HookListener>({"test.hookListener", "Listener", 1, {}}),
         make_script_registration<HookPublisher>({"test.hookPublisher", "Publisher", 1, {}}),
         make_script_registration<PoolEnemy>({"test.poolEnemy", "Enemy", 1, {}})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    std::vector<SceneInstanceHandle> owners;
    std::vector<std::uint64_t> cancelled;
    std::vector<std::stop_token> voices;
    ScriptAudioServices audio;
    audio.playSound = [](std::string_view, float) { return Result<void>::success(); };
    audio.playOwnedSound = [&](std::string_view, float, std::stop_token a_owner)
    {
        voices.push_back(std::move(a_owner));
        return Result<void>::success();
    };
    ScriptSceneServices scenes;
    scenes.request = [&](SceneInstanceHandle a_owner, std::string_view)
    {
        owners.push_back(a_owner);
        return Result<std::uint64_t>::success(owners.size());
    };
    scenes.ownsRequest = [&](std::uint64_t a_ticket, SceneInstanceHandle a_owner)
    { return a_ticket > 0 && a_ticket <= owners.size() && owners[a_ticket - 1] == a_owner; };
    scenes.status = [&](std::uint64_t a_ticket)
    {
        // 前の要求だけが遅れて完了する。次の Script に届いた場合は失敗
        return Result<std::uint32_t>::success(a_ticket < owners.size() ? CUE_SCRIPT_ASSET_READY : CUE_SCRIPT_ASSET_LOADING);
    };
    scenes.instance = [](std::uint64_t a_ticket)
    { return Result<SceneInstanceHandle>::success({1, static_cast<std::uint32_t>(a_ticket), 1}); };
    scenes.cancel = [&](std::uint64_t a_ticket)
    {
        cancelled.push_back(a_ticket);
        return Result<void>::success();
    };
    auto made = prepare({}, {}, nullptr, {}, std::move(scenes), std::move(audio));
    CUE_RUNTIME_SCRIPT_CHECK(made.has_value());
    auto fixture = made.take_value();
    auto &world = *fixture.world;
    SceneDescriptor scene;
    scene.name = "Enemy";
    scene.sceneId = "c0329000-0000-4000-8000-000000000021";
    auto &root = scene.objects.emplace_back();
    root.name = "Listener";
    root.objectId = k_objectId;
    root.scripts = {assignment(), assignment(k_secondScriptId)};
    root.scripts[0].typeId = "test.hookListener";
    root.scripts[1].typeId = "test.poolEnemy";
    auto &child = scene.objects.emplace_back();
    child.objectId = "c0329000-0000-4000-8000-000000000022";
    child.parentObjectId = k_objectId;
    child.name = "Publisher";
    child.scripts = {assignment("c0329000-0000-4000-8000-000000000023")};
    child.scripts.front().typeId = "test.hookPublisher";
    auto prefab = Prefab::create(std::move(scene));
    CUE_RUNTIME_SCRIPT_CHECK(prefab.has_value());
    auto prepared = create_prefab_pool(*prefab.try_value(), world, {1, 0, 1});
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value() && world.initialize().has_value() && g_hooks.steps.empty());
    auto pool = prepared.take_value();
    g_poolProbe.pool = pool.get();
    constexpr unsigned k_cycles = 8;
    for (unsigned i = 1; i <= k_cycles; ++i)
    {
        auto acquired = pool->acquire();
        CUE_RUNTIME_SCRIPT_CHECK(acquired.has_value());
        g_poolProbe.lease = acquired.take_value();
        g_poolProbe.shouldReturn = false;
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(owners.size() == i && owners.back() == g_poolProbe.lease.instance);
        CUE_RUNTIME_SCRIPT_CHECK(voices.size() == i && !voices.back().stop_requested());
        CUE_RUNTIME_SCRIPT_CHECK(g_poolProbe.hp.back() == 100 && g_hooks.received == i && !g_hooks.subscription.expired());
        auto request = g_poolProbe.request;
        if (i == k_cycles)
        {
            // 明示返却を忘れたまま Scene 所有者がプールを破棄する
            pool.reset();
        }
        else
        {
            g_poolProbe.shouldReturn = true;
            CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_poolProbe.hp.back() == 90);
            CUE_RUNTIME_SCRIPT_CHECK(pool->collect_returns().has_value());
        }
        CUE_RUNTIME_SCRIPT_CHECK(g_hooks.received == i && g_hooks.subscription.expired() && g_hooks.steps.ends_with("DS"));
        CUE_RUNTIME_SCRIPT_CHECK(voices.back().stop_requested() && request.status() == ScriptRequestStatus::Cancelled);
        CUE_RUNTIME_SCRIPT_CHECK(cancelled.size() == i && cancelled.back() == i && g_poolProbe.completions == 0);
    }
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(std::ranges::count(g_hooks.steps, 'D') == k_cycles &&
                             std::ranges::count(g_hooks.steps, 'S') == k_cycles && cancelled.size() == k_cycles);

    // 親の start で返却したら子の start も、開始済みの親の on_enable も実行しない
    g_hooks.steps.clear();
    auto early = create_prefab_pool(*prefab.try_value(), world, {1, 0, 1});
    CUE_RUNTIME_SCRIPT_CHECK(early.has_value());
    pool = early.take_value();
    auto acquired = pool->acquire();
    CUE_RUNTIME_SCRIPT_CHECK(acquired.has_value());
    g_poolProbe.pool = pool.get();
    g_poolProbe.lease = acquired.take_value();
    g_poolProbe.returnInStart = true;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_hooks.steps.starts_with("l") && g_hooks.steps.find_first_of("LpPy") == std::string::npos);
    CUE_RUNTIME_SCRIPT_CHECK(cancelled.size() == k_cycles + 1 && voices.back().stop_requested());
    pool.reset();

    // Scene 破棄時も失効直前の所有者として未完了の要求を取り消す
    g_poolProbe.returnInStart = false;
    SceneDescriptor level;
    level.name = "Level";
    level.sceneId = "c0329000-0000-4000-8000-000000000024";
    auto &enemy = level.objects.emplace_back();
    enemy.name = "Enemy";
    enemy.objectId = k_objectId;
    enemy.scripts = {assignment()};
    enemy.scripts.front().typeId = "test.poolEnemy";
    auto listener = Prefab::create(level);
    auto levelScene = Scene::create(std::move(level));
    CUE_RUNTIME_SCRIPT_CHECK(levelScene.has_value());
    auto instance = instantiate_scene(*levelScene.try_value(), world);
    CUE_RUNTIME_SCRIPT_CHECK(instance.has_value());
    CUE_RUNTIME_SCRIPT_CHECK(attach_scene_scripts(*levelScene.try_value(), world, *instance.try_value()).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
    auto pending = g_poolProbe.request;
    CUE_RUNTIME_SCRIPT_CHECK(pending.status() == ScriptRequestStatus::Loading);
    CUE_RUNTIME_SCRIPT_CHECK(world.destroy_scene_instance(*instance.try_value()).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && pending.status() == ScriptRequestStatus::Cancelled);
    CUE_RUNTIME_SCRIPT_CHECK(cancelled.size() == k_cycles + 2 && g_poolProbe.completions == 0);

    // 常駐 Script がイベントを発行しても、購読中の敵が鳴らした音だけを貸出と一緒に停止する
    CUE_RUNTIME_SCRIPT_CHECK(listener.has_value());
    auto publisher = assignment();
    publisher.typeId = "test.hookPublisher";
    auto scripts = world.add_component<ScriptComponent>(fixture.entity);
    CUE_RUNTIME_SCRIPT_CHECK(scripts.has_value() && (*scripts.try_value())->set_scripts({publisher}).has_value());
    auto eventPool = create_prefab_pool(*listener.try_value(), world, {1, 0, 1});
    CUE_RUNTIME_SCRIPT_CHECK(eventPool.has_value());
    pool = eventPool.take_value();
    auto eventLease = pool->acquire();
    CUE_RUNTIME_SCRIPT_CHECK(eventLease.has_value());
    g_poolProbe.pool = pool.get();
    g_poolProbe.lease = eventLease.take_value();
    g_hooks.signal = &signal;
    const auto before = voices.size();
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && voices.size() == before + 2);
    CUE_RUNTIME_SCRIPT_CHECK(voices[before] == voices.back() && !voices.back().stop_requested());
    CUE_RUNTIME_SCRIPT_CHECK(pool->release(g_poolProbe.lease).has_value() && pool->collect_returns().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && voices.back().stop_requested() && voices.size() == before + 2);
    g_hooks.signal = nullptr;
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    g_poolProbe = {};
    return 0;
}

/// @brief Scene の前方に購読者、後方に発行者を配置する。実行中追加の場合は空の World を先に開始する
cue::Result<Fixture> prepare_hooks(bool a_addWhileRunning, cue::scriptDiagnosticCallback a_report = {})
{
    using namespace cue;
    g_hooks = {};
    g_hooks.shouldReport = static_cast<bool>(a_report);
    auto module = ScriptModule::create(
        {make_script_registration<HookListener>({"test.hookListener", "Listener", 1, {}}),
         make_script_registration<HookPublisher>({"test.hookPublisher", "Publisher", 1, {}})});
    if (!module.has_value())
    {
        return Result<Fixture>::failure(*module.try_error());
    }
    g_module = module.take_value();
    auto prepared = prepare({}, std::move(a_report));
    if (!prepared.has_value())
    {
        return prepared;
    }
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    if (a_addWhileRunning)
    {
        auto started = world.initialize();
        if (!started.has_value())
        {
            return Result<Fixture>::failure(*started.try_error());
        }
    }
    auto other = world.create_entity(fixture.instance, "07f695ee-3883-42fc-8d71-0eaf8f75495e", "Publisher");
    if (!other.has_value())
    {
        return Result<Fixture>::failure(*other.try_error());
    }
    auto listener = assignment(k_firstScriptId);
    listener.typeId = "test.hookListener";
    auto publisher = assignment(k_secondScriptId);
    publisher.typeId = "test.hookPublisher";
    auto add = [&](EntityHandle a_entity, ScriptDescriptor a_script)
    {
        auto scripts = world.add_component<ScriptComponent>(a_entity);
        return scripts.has_value() ? (*scripts.try_value())->set_scripts({std::move(a_script)})
                                   : Result<void>::failure(*scripts.try_error());
    };
    auto inserted = add(fixture.entity, std::move(listener));
    if (!inserted.has_value())
    {
        return Result<Fixture>::failure(*inserted.try_error());
    }
    inserted = add(*other.try_value(), std::move(publisher));
    return inserted.has_value() ? Result<Fixture>::success(std::move(fixture))
                                : Result<Fixture>::failure(*inserted.try_error());
}

/// @brief 最初と実行中の両方で開始を揃え、繰返し、無効化、削除後の購読寿命を確認する
int test_enable_lifecycle()
{
    using namespace std::chrono_literals;
    for (const bool addWhileRunning : {false, true})
    {
        CUE_RUNTIME_SCRIPT_CHECK(reset_module());
        auto prepared = prepare_hooks(addWhileRunning);
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        auto &world = *fixture.world;
        if (!addWhileRunning)
        {
            CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value() && g_hooks.steps == "lpLP");
        }
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_hooks.steps == "lpLPxy" && g_hooks.received == 1);
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_hooks.steps == "lpLPxyxy" &&
                                 g_hooks.received == 2);

        CUE_RUNTIME_SCRIPT_CHECK(world.set_active(fixture.entity, false).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && world.update(1ms).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(g_hooks.steps == "lpLPxyxyDyy" && g_hooks.received == 2 &&
                                 g_hooks.subscription.expired());
        CUE_RUNTIME_SCRIPT_CHECK(world.set_active(fixture.entity, true).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_hooks.steps == "lpLPxyxyDyyLxy" &&
                                 g_hooks.received == 3 && !g_hooks.subscription.expired());
        CUE_RUNTIME_SCRIPT_CHECK(world.destroy_entity(fixture.entity).has_value());
        CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_hooks.steps == "lpLPxyxyDyyLxyDSy" &&
                                 g_hooks.received == 3 && g_hooks.subscription.expired());
        CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    }
    return 0;
}

/// @brief 購読先の無効化や破棄予約と同じ Update で発行した通知は配送せず、再有効化後は一度だけ届ける
int test_event_after_entity_change()
{
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto prepared = prepare_hooks(false);
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_hooks.received == 1);
    g_hooks.listenerChange = HookProbe::ListenerChange::Disable;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_hooks.received == 1 && g_hooks.subscription.expired());
    CUE_RUNTIME_SCRIPT_CHECK(world.set_active(fixture.entity, true).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_hooks.received == 2 && !g_hooks.subscription.expired());
    g_hooks.listenerChange = HookProbe::ListenerChange::Destroy;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_hooks.received == 2 && g_hooks.subscription.expired());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value() && g_hooks.received == 2);
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    return 0;
}

/// @brief 同期呼出とイベント購読先の発信元を記録し、配送後は発行者に戻ることを確認する
int test_event_diagnostic_sender()
{
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    std::vector<std::array<std::string, 3>> reports;
    auto prepared = prepare_hooks(false, [&](const cue::ScriptDiagnostic &a_diagnostic)
    {
        reports.push_back({std::string(a_diagnostic.text), std::string(a_diagnostic.typeId),
                           std::string(a_diagnostic.instanceId)});
    });
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value() && world.update(1ms).has_value());
    const decltype(reports) expected{
        {"subscribe", "test.hookPublisher", k_secondScriptId},
        {"received", "test.hookListener", k_firstScriptId},
        {"published", "test.hookPublisher", k_secondScriptId}};
    CUE_RUNTIME_SCRIPT_CHECK(reports == expected);
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    return 0;
}

/// @brief Enable の途中、または Disable で失敗しても回収を一度だけ実行する
int test_enable_failures()
{
    using namespace std::chrono_literals;
    for (const bool failEnable : {false, true})
    {
        CUE_RUNTIME_SCRIPT_CHECK(reset_module());
        auto prepared = prepare_hooks(false);
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        auto &world = *fixture.world;
        g_hooks.shouldFailEnable = failEnable;
        auto failed = world.initialize();
        if (!failEnable)
        {
            CUE_RUNTIME_SCRIPT_CHECK(failed.has_value() && world.set_active(fixture.entity, false).has_value());
            g_hooks.shouldFailDisable = true;
            failed = world.update(1ms);
        }
        CUE_RUNTIME_SCRIPT_CHECK(!failed.has_value() && failed.try_error()->operation ==
            (failEnable ? "Script:HookListener.enable" : "Script:HookListener.disable"));
        auto stopped = world.shutdown();
        CUE_RUNTIME_SCRIPT_CHECK(!stopped.has_value() &&
                                 stopped.try_error()->operation == failed.try_error()->operation &&
                                 g_hooks.subscription.expired() && g_hooks.received == 0);
        CUE_RUNTIME_SCRIPT_CHECK(g_hooks.steps == (failEnable ? "lpLDS" : "lpLPDS"));
        CUE_RUNTIME_SCRIPT_CHECK(!world.shutdown().has_value() &&
                                 g_hooks.steps == (failEnable ? "lpLDS" : "lpLPDS"));
    }
    return 0;
}

bool g_sawPartialTransform = false;

class TransformCommands final : public cue::Behaviour
{
  public:
    /// @brief 新しい署名で省略引数・所有値・演算子を実際の World に適用する
    void update() override
    {
        using namespace std::chrono_literals;
        using cue::ErrorCategory;
        if (delta_time() != 10ms || std::abs(delta_time_seconds() - 0.01f) > 1e-8f)
        {
            throw cue::Error{ErrorCategory::InvalidState, "TransformCommands.delta_time"};
        }
        if (m_firstUpdate)
        {
            m_firstUpdate = false;
            if (cue::math::length(transform.position) != 0.0f)
            {
                throw cue::Error{ErrorCategory::InvalidState, "TransformCommands.initial_length"};
            }
            transform.translate(1.0f);
            transform.translate(1.0f, 2.0f);
            transform.translate(1.0f, 2.0f, 3.0f);
            transform.translate(cue::math::float3{1.0f, 1.0f, 4.0f});
            auto position = transform.position.get();
            if (!position.has_value() || position.try_value()->x != 4.0f || position.try_value()->y != 5.0f ||
                position.try_value()->z != 7.0f)
            {
                throw cue::Error{ErrorCategory::InvalidState, "TransformCommands.position"};
            }
            const float distance = cue::math::length(transform.position);
            if (std::abs(distance - std::sqrt(90.0f)) > 1e-5f)
            {
                throw cue::Error{ErrorCategory::InvalidState, "TransformCommands.length"};
            }
            auto rejected = transform.try_translate(8.0f, (std::numeric_limits<float>::infinity)());
            auto value = transform.get();
            if (rejected.has_value() || value.position.x != 4.0f || value.position.y != 5.0f)
            {
                throw cue::Error{ErrorCategory::InvalidState, "TransformCommands.partial_translate"};
            }
            value.scale.y = 3.0f;
            transform.set(value);
            transform.scale.x *= 2.0f;

            transform.rotate.x += 90.0f;
            transform.rotate.y -= 90.0f;
            auto rotated = transform.rotate.z.add(90.0f);
            if (!rotated.has_value())
            {
                throw *rotated.try_error();
            }
            if (transform.rotate.z.add((std::numeric_limits<float>::infinity)()).has_value())
            {
                throw cue::Error{ErrorCategory::InvalidState, "TransformCommands.invalid_rotation"};
            }
        }
        else
        {
            transform.position.x += 1.0f;
            transform.position.y = (std::numeric_limits<float>::infinity)();
            auto position = transform.position.get();
            g_sawPartialTransform = position.has_value() && position.try_value()->x == 5.0f &&
                                    position.try_value()->y == 5.0f;
        }
    }

  private:
    bool m_firstUpdate = true;
};

/// @brief Transform の変更と数学関数による読み取りを検証し、失敗が Callback 境界で伝わることを確認する
int test_transform_commands()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto module = ScriptModule::create(
        {make_script_registration<TransformCommands>({"test.transform", "Transform", 1, {}})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    auto script = assignment();
    script.typeId = "test.transform";
    auto prepared = prepare({script});
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->initialize().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(fixture.world->update(10ms).has_value());
    auto component = fixture.world->get_component<TransformComponent>(fixture.entity);
    CUE_RUNTIME_SCRIPT_CHECK(component.has_value());
    const auto &value = (*component.try_value())->local();
    CUE_RUNTIME_SCRIPT_CHECK(value.position == math::float3{4.0f, 5.0f, 7.0f});
    CUE_RUNTIME_SCRIPT_CHECK(value.scale == math::float3{2.0f, 3.0f, 1.0f});
    // 固定軸で X → -Y → Z の順に回すと、+Y が +Z、-X、-Y の順に移る
    auto direction = math::rotate(value.rotation, math::float3{0.0f, 1.0f, 0.0f});
    CUE_RUNTIME_SCRIPT_CHECK(direction.has_value() &&
                             math::length(*direction.try_value() - math::float3{0.0f, -1.0f, 0.0f}) < 1e-5f);
    CUE_RUNTIME_SCRIPT_CHECK(math::nearly_equal(math::dot(value.rotation, value.rotation), 1.0f));
    g_sawPartialTransform = false;
    auto failed = fixture.world->update(10ms);
    CUE_RUNTIME_SCRIPT_CHECK(!failed.has_value() && g_sawPartialTransform &&
                             failed.try_error()->operation == "Script:Math.Transform.to_matrix.non_finite");
    auto stopped = fixture.world->shutdown();
    CUE_RUNTIME_SCRIPT_CHECK(!stopped.has_value() && stopped.try_error()->operation == failed.try_error()->operation);

    auto withoutTransform = prepare({script});
    CUE_RUNTIME_SCRIPT_CHECK(withoutTransform.has_value());
    auto missing = withoutTransform.take_value();
    CUE_RUNTIME_SCRIPT_CHECK(missing.world->initialize().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(missing.world->remove_component<TransformComponent>(missing.entity).has_value());
    auto readFailed = missing.world->update(10ms);
    CUE_RUNTIME_SCRIPT_CHECK(!readFailed.has_value() &&
                             readFailed.try_error()->operation == "Script:World.component_missing");
    return 0;
}
struct AsyncDeactivationState final
{
    cue::ScriptSceneRequest first;
    cue::ScriptSceneRequest second;
    unsigned enabled = 0;
    unsigned disabled = 0;
    unsigned updates = 0;
    bool disableInStart = false;
    bool completed = false;
} g_asyncDeactivation;

class AsyncDeactivation final : public cue::Behaviour
{
  public:
    /// @brief start または最初の完了通知で自身を無効化し、残る要求を停止させる
    void start() override
    {
        g_asyncDeactivation.first = load_scene_async({"first"}, [this](cue::ScriptSceneInstance)
        {
            g_asyncDeactivation.completed = true;
            game_object_ref().set_active(false);
        });
        if (g_asyncDeactivation.disableInStart)
        {
            game_object_ref().set_active(false);
            return;
        }
        g_asyncDeactivation.second = load_scene_async({"second"}, [](cue::ScriptSceneInstance)
        {
            throw cue::Error{cue::ErrorCategory::InvalidState, "Fixture.async_notification_after_disable"};
        });
    }
    /// @brief 開始中に無効化された場合には有効化通知が来ないことを確認する
    void on_enable() override { ++g_asyncDeactivation.enabled; }
    /// @brief 有効化した Instance だけに無効化通知が来ることを確認する
    void on_disable() override { ++g_asyncDeactivation.disabled; }
    /// @brief 完了通知が自身を無効化したフレームでは本来の Update に進まない
    void update() override { ++g_asyncDeactivation.updates; }
};

/// @brief 有効化前と完了通知中の無効化で、後続の要求を次の Scene 公開前に取り消す
int test_async_deactivation()
{
    using namespace cue;
    using namespace std::chrono_literals;
    for (const bool disableInStart : {true, false})
    {
        CUE_RUNTIME_SCRIPT_CHECK(reset_module());
        auto module = ScriptModule::create(
            {make_script_registration<AsyncDeactivation>({"test.async_deactivation", "Async Deactivation", 1, {}})});
        CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
        g_module = module.take_value();
        g_asyncDeactivation = {};
        g_asyncDeactivation.disableInStart = disableInStart;
        unsigned cancelled = 0;
        ScriptSceneServices scenes;
        scenes.request = [](SceneInstanceHandle, std::string_view a_id)
        {
            return Result<std::uint64_t>::success(a_id == "first" ? 1 : 2);
        };
        scenes.status = [disableInStart](std::uint64_t a_ticket)
        {
            return Result<std::uint32_t>::success(disableInStart || a_ticket == 2
                                                      ? CUE_SCRIPT_ASSET_LOADING : CUE_SCRIPT_ASSET_READY);
        };
        scenes.instance = [](std::uint64_t a_ticket)
        {
            return Result<SceneInstanceHandle>::success({1, static_cast<std::uint32_t>(a_ticket), 1});
        };
        scenes.cancel = [&](std::uint64_t a_ticket)
        {
            if (a_ticket != (disableInStart ? 1u : 2u))
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Fixture.async_unexpected_cancellation"});
            }
            ++cancelled;
            return Result<void>::success();
        };
        auto script = assignment();
        script.typeId = "test.async_deactivation";
        auto prepared = prepare({script}, {}, nullptr, {}, std::move(scenes));
        CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
        auto fixture = prepared.take_value();
        auto &world = *fixture.world;
        CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value());
        if (disableInStart)
        {
            CUE_RUNTIME_SCRIPT_CHECK(g_asyncDeactivation.first.status() == ScriptRequestStatus::Cancelled);
            CUE_RUNTIME_SCRIPT_CHECK(g_asyncDeactivation.enabled == 0 && g_asyncDeactivation.disabled == 0);
        }
        else
        {
            CUE_RUNTIME_SCRIPT_CHECK(world.update(1ms).has_value());
            CUE_RUNTIME_SCRIPT_CHECK(g_asyncDeactivation.completed);
            CUE_RUNTIME_SCRIPT_CHECK(g_asyncDeactivation.first.status() == ScriptRequestStatus::Ready);
            CUE_RUNTIME_SCRIPT_CHECK(g_asyncDeactivation.second.status() == ScriptRequestStatus::Cancelled);
            CUE_RUNTIME_SCRIPT_CHECK(g_asyncDeactivation.enabled == 1 && g_asyncDeactivation.disabled == 1);
        }
        CUE_RUNTIME_SCRIPT_CHECK(g_asyncDeactivation.updates == 0 && cancelled == 1);
        CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    }
    g_asyncDeactivation = {};
    return 0;
}

unsigned g_objectRefUpdates = 0;

/// @brief 高水準参照が各 Callback の World 正本を読み、失効を検出することを確認する
class ReadObjectReferences final : public cue::Behaviour
{
  public:
    /// @brief 検索失敗、実状態、親子同期、Camera 設定と削除後の参照を順に検証する
    void update() override
    {
        using namespace cue;
        auto parent = find_object("Parent");
        if (!parent)
        {
            throw Error{ErrorCategory::InvalidState, "ObjectRef.parent_missing"};
        }
        if (g_objectRefUpdates == 0)
        {
            auto missing = find_object("Missing");
            bool rejectedMissing = false;
            try
            {
                (void)missing.is_active();
            }
            catch (const Error &)
            {
                rejectedMissing = true;
            }
            if (missing || missing.try_object().has_value() || !rejectedMissing)
            {
                throw Error{ErrorCategory::InvalidState, "ObjectRef.missing_access"};
            }

            m_target = std::make_unique<GameObjectRef>(find_by_name("Target"));
            if (!*m_target || !m_target->is_active())
            {
                throw Error{ErrorCategory::InvalidState, "ObjectRef.initial_active"};
            }
            m_target->set_active(false);
            auto value = m_target->transform.get();
            value.position = {2.0f, 3.0f, 4.0f};
            m_target->transform.set(value);
            m_target->transform.translate(1.0f);
            if (m_target->is_active() || m_target->transform.get().position != math::float3{3.0f, 3.0f, 4.0f})
            {
                throw Error{ErrorCategory::InvalidState, "ObjectRef.inactive_transform"};
            }
            m_target->set_active(true);
            if (!m_target->is_active())
            {
                throw Error{ErrorCategory::InvalidState, "ObjectRef.reactivated"};
            }
            m_target->set_parent(parent);

            auto cameraObject = find_object("Camera");
            cameraObject.set_main_camera();
            auto camera = main_camera();
            if (!camera || std::abs(camera.vertical_fov_degrees() - 60.0f) > 1e-4f)
            {
                throw Error{ErrorCategory::InvalidState, "CameraRef.initial_projection"};
            }
            camera.set_vertical_fov_degrees(75.0f);
            bool rejectedFov = false;
            try
            {
                camera.set_vertical_fov_degrees(180.0f);
            }
            catch (const Error &)
            {
                rejectedFov = true;
            }
            if (!rejectedFov || std::abs(camera.vertical_fov_degrees() - 75.0f) > 1e-4f)
            {
                throw Error{ErrorCategory::InvalidState, "CameraRef.fov_rollback"};
            }
            // 画角・位置はただちに反映し、Host が適用していない表示要求だけは投影に含めない
            cameraObject.transform.translate(2.0f);
            auto self = game_object();
            auto request = script::require(self.display_settings());
            request.aspectWidth = 1;
            request.aspectHeight = 1;
            script::require(self.set_display_settings(request));
            const auto ray = script::require(self.screen_point_to_ray({1, 0.5f}));
            const auto point = script::require(self.world_to_screen_point({3, 0, -1}));
            const auto extent = std::tan(math::degrees_to_radians(37.5f)) * (16.0f / 9.0f);
            if (!ray.isValid || ray.origin.x != 2 || std::abs(ray.direction.x / -ray.direction.z - extent) > 1e-5f ||
                !point.isInFrustum || std::abs(point.position.x - (0.5f + 0.5f / extent)) > 1e-5f)
            {
                throw Error{ErrorCategory::InvalidState, "CameraRef.requested_aspect"};
            }
        }
        else if (g_objectRefUpdates == 1)
        {
            const auto actualParent = m_target->parent();
            if (!actualParent ||
                script::require(actualParent.try_object()).handle().index !=
                    script::require(parent.try_object()).handle().index ||
                m_target->world_transform().position != math::float3{13.0f, 3.0f, 4.0f})
            {
                throw Error{ErrorCategory::InvalidState, "ObjectRef.parent_synchronization"};
            }
            m_target->clear_parent();
            const auto point = script::require(game_object().world_to_screen_point({3, 0, -1}));
            if (!point.isValid || point.isInFrustum || point.position.x <= 1)
            {
                throw Error{ErrorCategory::InvalidState, "CameraRef.applied_aspect"};
            }
            clear_main_camera();
            auto camera = main_camera();
            bool rejectedCamera = false;
            try
            {
                (void)camera.vertical_fov_degrees();
            }
            catch (const Error &)
            {
                rejectedCamera = true;
            }
            if (camera || !rejectedCamera)
            {
                throw Error{ErrorCategory::InvalidState, "CameraRef.cleared_access"};
            }
        }
        else if (g_objectRefUpdates == 2)
        {
            if (m_target->parent() || m_target->world_transform().position != math::float3{3.0f, 3.0f, 4.0f})
            {
                throw Error{ErrorCategory::InvalidState, "ObjectRef.clear_parent"};
            }
            m_target->destroy();
            if (*m_target)
            {
                throw Error{ErrorCategory::InvalidState, "ObjectRef.pending_destruction"};
            }
        }
        else
        {
            bool rejectedDestroyed = false;
            try
            {
                (void)m_target->transform.get();
            }
            catch (const Error &)
            {
                rejectedDestroyed = true;
            }
            if (*m_target || m_target->try_object().has_value() || !rejectedDestroyed)
            {
                throw Error{ErrorCategory::InvalidState, "ObjectRef.destroyed_access"};
            }
        }
        ++g_objectRefUpdates;
    }

  private:
    std::unique_ptr<cue::GameObjectRef> m_target;
};

/// @brief 実際の World と Script Module を経由し、参照操作の成功と失敗後の正本を確認する
int test_object_references()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto module = ScriptModule::create(
        {make_script_registration<ReadObjectReferences>({"test.references", "References", 1, {}})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    auto script = assignment();
    script.typeId = "test.references";
    ScriptDisplayState display;
    auto prepared = prepare({script}, {}, nullptr, {}, {}, {}, &display);
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    auto parent = world.create_entity(fixture.instance, "c07fc037-e58b-45cc-a3a3-379a6346a633", "Parent");
    auto target = world.create_entity(fixture.instance, "143d232f-88a1-44dd-8949-0f5395b0374f", "Target");
    auto camera = world.create_entity(fixture.instance, "17d0b5db-7742-4c4b-9338-7dcac370166f", "Camera");
    CUE_RUNTIME_SCRIPT_CHECK(parent.has_value() && target.has_value() && camera.has_value());
    auto parentTransform = world.add_component<TransformComponent>(*parent.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(parentTransform.has_value());
    math::floatTransform parentValue;
    parentValue.position.x = 10.0f;
    CUE_RUNTIME_SCRIPT_CHECK((*parentTransform.try_value())->set_local(parentValue).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.add_component<TransformComponent>(*target.try_value()).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.add_component<TransformComponent>(*camera.try_value()).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.add_component<CameraComponent>(*camera.try_value()).has_value());
    g_objectRefUpdates = 0;
    CUE_RUNTIME_SCRIPT_CHECK(world.initialize().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(10ms).has_value() && g_objectRefUpdates == 1);
    auto actualCamera = world.main_camera();
    auto cameraComponent = world.get_component<CameraComponent>(*camera.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(actualCamera.has_value() && *actualCamera.try_value() == *camera.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(cameraComponent.has_value());
    const auto actualFov = (*cameraComponent.try_value())->projection().verticalFovRadians;
    CUE_RUNTIME_SCRIPT_CHECK(std::abs(math::radians_to_degrees(actualFov) - 75.0f) < 1e-4f);
    CUE_RUNTIME_SCRIPT_CHECK(display.revision == 1);
    display.cameraAspect = ScriptDisplayState::game_view_aspect(display.settings);
    CUE_RUNTIME_SCRIPT_CHECK(world.update(10ms).has_value() && g_objectRefUpdates == 2);
    actualCamera = world.main_camera();
    CUE_RUNTIME_SCRIPT_CHECK(actualCamera.has_value() && !actualCamera.try_value()->has_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(10ms).has_value() && g_objectRefUpdates == 3);
    auto alive = world.is_alive(*target.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(alive.has_value() && !*alive.try_value());
    CUE_RUNTIME_SCRIPT_CHECK(world.update(10ms).has_value() && g_objectRefUpdates == 4);
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value());
    return 0;
}

struct ObservedCollision final
{
    cue::CollisionPhase phase;
    std::uint32_t receiver;
    bool isTrigger;
    bool isOtherAlive;
    [[nodiscard]] bool operator==(const ObservedCollision &) const = default;
};

std::vector<ObservedCollision> g_collisions;
bool g_shouldThrowCollision = false;
std::vector<std::uint32_t> g_animationEvents;

class ObserveCollision final : public cue::Behaviour
{
  public:
    /// @brief 通常の更新を行った Tick と接触 Callback の Tick を照合する
    void update() override { m_tick = update_tick(); }
    /// @brief 同じ Tick で対象の有効な Script だけが受け取ったことを確認する
    void on_animation_event(std::uint32_t a_clip, std::uint32_t a_eventId) override
    {
        if (a_clip == 4 && update_tick() == m_tick)
        {
            g_animationEvents.push_back(a_eventId);
        }
    }
    /// @brief 新しい接触が届いたことを記録する
    void OnCollisionEnter(const cue::ScriptCollision &a_event) override
    {
        observe(cue::CollisionPhase::Enter, a_event);
    }
    /// @brief 継続する接触が届いたことを記録する
    void OnCollisionStay(const cue::ScriptCollision &a_event) override
    {
        observe(cue::CollisionPhase::Stay, a_event);
    }
    /// @brief 接触終了と相手の寿命を記録する
    void OnCollisionExit(const cue::ScriptCollision &a_event) override
    {
        observe(cue::CollisionPhase::Exit, a_event);
    }

  private:
    /// @brief Callback の時刻と Entity 参照を実際の Game Module から検証する
    void observe(cue::CollisionPhase a_phase, const cue::ScriptCollision &a_event)
    {
        using namespace std::chrono_literals;
        if (g_shouldThrowCollision)
        {
            throw cue::Error{cue::ErrorCategory::Fatal, "Fixture.collision_failure"};
        }
        if (m_tick == 0 || update_tick() != m_tick || delta_time() != 2ms)
        {
            throw cue::Error{cue::ErrorCategory::Fatal, "Fixture.collision_context"};
        }
        g_collisions.push_back({a_phase, game_object().handle().index, a_event.isTrigger,
                                static_cast<bool>(a_event.other)});
    }
    std::uint64_t m_tick = 0;
};

class CollisionDispatchFixture final : public cue::WorldSystem
{
  public:
    /// @brief 物理 System と同じ位相で接触を送れるようにする
    explicit CollisionDispatchFixture(cue::ScriptSystem &a_scripts) : m_scripts(a_scripts)
    {
    }
    /// @brief 通常の Script 更新の後に接触通知を行う
    cue::WorldSystemDesc describe() const override
    {
        cue::WorldSystemDesc desc;
        desc.phase = cue::WorldSystemPhase::PostUpdate;
        return desc;
    }
    /// @brief Test が与えた 1 件の接触を通常の通知入口へ送る
    cue::Result<void> update(cue::World &a_world, const cue::WorldUpdateContext &) override
    {
        auto result = m_scripts.dispatch_collision_events(a_world, std::span(&event, 1));
        if (!result.has_value() || !includeLate)
        {
            return result;
        }
        return m_scripts.dispatch_late_update(a_world);
    }

    cue::CollisionEvent event{};
    bool includeLate = false;

  private:
    cue::ScriptSystem &m_scripts;
};

std::string g_phaseTrace;

class PhaseProbe final : public cue::Behaviour
{
  public:
    /// @brief 通常 Update だけを省略した生成型と同じ実行リストを要求する
    [[nodiscard]] std::uint32_t callback_mask() const noexcept override
    {
        return CUE_SCRIPT_ALL_CALLBACKS & ~static_cast<std::uint32_t>(CUE_SCRIPT_UPDATE);
    }
    /// @brief 初回の準備を記録する
    void awake() override { g_phaseTrace += 'A'; }
    /// @brief 一度だけ開始したことを記録する
    void start() override { g_phaseTrace += 'S'; }
    /// @brief 再有効化を含めて記録する
    void on_enable() override { g_phaseTrace += 'E'; }
    /// @brief 無効化通知を記録する
    void on_disable() override { g_phaseTrace += 'D'; }
    /// @brief 再有効化では呼ばれない破棄を記録する
    void on_destroy() override { g_phaseTrace += 'X'; }
    /// @brief 休止の開始と終了を区別する
    void on_application_pause(bool a_paused) override { g_phaseTrace += a_paused ? 'P' : 'p'; }
    /// @brief 入力捕捉の変化を区別する
    void on_application_focus(bool a_focused) override { g_phaseTrace += a_focused ? 'F' : 'f'; }
    /// @brief 接触の前に固定更新を記録する
    void fixed_update() override { g_phaseTrace += 'U'; }
    /// @brief 購読を省いた更新への誤配送を検知する
    void update() override { g_phaseTrace += '!'; }
    /// @brief 接触通知の後に後処理を記録する
    void late_update() override { g_phaseTrace += 'L'; }
    /// @brief Trigger が Collision と二重配送されないことを確認する
    void OnCollisionEnter(const cue::ScriptCollision &) override { g_phaseTrace += 'C'; }
    /// @brief Trigger との重複開始を記録する
    void OnTriggerEnter(const cue::ScriptCollision &) override { g_phaseTrace += 'T'; }
    /// @brief Trigger との重複継続を記録する
    void OnTriggerStay(const cue::ScriptCollision &) override { g_phaseTrace += 't'; }
    /// @brief Trigger との重複終了を記録する
    void OnTriggerExit(const cue::ScriptCollision &) override { g_phaseTrace += 'x'; }
};

/// @brief 初期化・入力切替・固定更新・接触・後処理・再開・停止の順序と実行リストの寿命を検証する
int test_phase_schedule()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    g_phaseTrace.clear();
    auto module = ScriptModule::create({make_script_registration<PhaseProbe>({"test.phase", "Phase", 1, {}})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    auto script = assignment();
    script.typeId = "test.phase";
    auto prepared = prepare({script});
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    auto other = world.create_entity(fixture.instance, "59b9559f-4b65-458d-9cde-00a57296e077", "Other");
    CUE_RUNTIME_SCRIPT_CHECK(other.has_value());
    auto dispatch = std::make_unique<CollisionDispatchFixture>(*fixture.scripts);
    auto *events = dispatch.get();
    events->includeLate = true;
    events->event = {fixture.entity, *other.try_value(), CollisionPhase::Enter, true};
    CUE_RUNTIME_SCRIPT_CHECK(world.add_system(std::move(dispatch)).has_value() && world.initialize().has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_phaseTrace == "ASE" && fixture.scripts->schedule_builds() == 1);
    GameInputFrame captured{};
    captured.isCaptured = true;
    fixture.scripts->set_input_frame(captured);
    CUE_RUNTIME_SCRIPT_CHECK(world.update(2ms).has_value() && g_phaseTrace == "ASEUTL");
    CUE_RUNTIME_SCRIPT_CHECK(!fixture.scripts->dispatch_late_update(world).has_value());
    events->event.phase = CollisionPhase::Stay;
    fixture.scripts->set_input_frame({});
    CUE_RUNTIME_SCRIPT_CHECK(world.update(2ms).has_value() && g_phaseTrace == "ASEUTLfPUtL");
    events->event.phase = CollisionPhase::Exit;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(2ms).has_value() && g_phaseTrace == "ASEUTLfPUtLUxL");
    events->event.phase = CollisionPhase::Enter;
    events->event.isTrigger = false;
    fixture.scripts->set_input_frame(captured);
    CUE_RUNTIME_SCRIPT_CHECK(world.update(2ms).has_value() && g_phaseTrace == "ASEUTLfPUtLUxLpFUCL");
    CUE_RUNTIME_SCRIPT_CHECK(fixture.scripts->schedule_builds() == 1);
    g_phaseTrace.clear();
    CUE_RUNTIME_SCRIPT_CHECK(world.set_active(fixture.entity, false).has_value() && world.update(2ms).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_phaseTrace == "D" && fixture.scripts->schedule_builds() == 2);
    CUE_RUNTIME_SCRIPT_CHECK(world.set_active(fixture.entity, true).has_value() && world.update(2ms).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_phaseTrace == "DEUCL" && fixture.scripts->schedule_builds() == 3);
    CUE_RUNTIME_SCRIPT_CHECK(world.shutdown().has_value() && g_phaseTrace == "DEUCLDX");
    return 0;
}

/// @brief 接触通知が両者の有効な Script に届き、破棄済み参照と例外を安全に処理する
int test_collision_dispatch()
{
    using namespace cue;
    using namespace std::chrono_literals;
    CUE_RUNTIME_SCRIPT_CHECK(reset_module());
    auto module = ScriptModule::create(
        {make_script_registration<ObserveCollision>({"test.collision", "Collision", 1, {}})});
    CUE_RUNTIME_SCRIPT_CHECK(module.has_value());
    g_module = module.take_value();
    auto script = assignment();
    script.typeId = "test.collision";
    auto disabled = script;
    disabled.instanceId = k_secondScriptId;
    disabled.isEnabled = false;
    auto prepared = prepare({script, disabled});
    CUE_RUNTIME_SCRIPT_CHECK(prepared.has_value());
    auto fixture = prepared.take_value();
    auto &world = *fixture.world;
    auto created = world.create_entity(fixture.instance, "59b9559f-4b65-458d-9cde-00a57296e077", "Other");
    CUE_RUNTIME_SCRIPT_CHECK(created.has_value());
    const auto other = *created.try_value();
    auto component = world.add_component<ScriptComponent>(other);
    CUE_RUNTIME_SCRIPT_CHECK(component.has_value() && (*component.try_value())->set_scripts({script}).has_value());
    auto dispatch = std::make_unique<CollisionDispatchFixture>(*fixture.scripts);
    auto *events = dispatch.get();
    events->event = {fixture.entity, other, CollisionPhase::Enter, true};
    CUE_RUNTIME_SCRIPT_CHECK(world.add_system(std::move(dispatch)).has_value() && world.initialize().has_value());

    g_collisions.clear();
    g_shouldThrowCollision = false;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(2ms).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_collisions == std::vector<ObservedCollision>{
        {CollisionPhase::Enter, fixture.entity.index, true, true}, {CollisionPhase::Enter, other.index, true, true}});
    g_animationEvents.clear();
    CUE_RUNTIME_SCRIPT_CHECK(fixture.scripts->dispatch_animation_event(world, fixture.entity, 4, 17).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_animationEvents == std::vector<std::uint32_t>{17});

    g_collisions.clear();
    events->event.phase = CollisionPhase::Stay;
    CUE_RUNTIME_SCRIPT_CHECK(world.update(2ms).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_collisions == std::vector<ObservedCollision>{
        {CollisionPhase::Stay, fixture.entity.index, true, true}, {CollisionPhase::Stay, other.index, true, true}});

    g_collisions.clear();
    events->event.phase = CollisionPhase::Exit;
    CUE_RUNTIME_SCRIPT_CHECK(world.destroy_entity(other).has_value() && world.update(2ms).has_value());
    CUE_RUNTIME_SCRIPT_CHECK(g_collisions == std::vector<ObservedCollision>{
        {CollisionPhase::Exit, fixture.entity.index, true, false}});

    g_shouldThrowCollision = true;
    const auto failed = world.update(2ms);
    CUE_RUNTIME_SCRIPT_CHECK(!failed.has_value() && failed.try_error()->operation == "Script:Fixture.collision_failure");
    const auto stopped = world.shutdown();
    CUE_RUNTIME_SCRIPT_CHECK(!stopped.has_value() && stopped.try_error()->operation == failed.try_error()->operation);
    return 0;
}
} // namespace

/// @brief GPU / Editor を起動せず SDK・C ABI・World・Scene の接続契約を検証する
int main()
{
#if defined(_WIN32)
    if (const int assets = test_asset_scene_lifetime(); assets != 0)
        return assets;
#endif
    for (auto test : {test_lifecycle,
                      test_managed_state_lifetime,
                      test_multiple_and_instances,
                      test_script_order,
                      test_diagnostics,
                      test_audio_api,
                      test_spline_api,
                      test_material_parameters,
                      test_animation_controller_inputs,
                      test_hardware_api,
                      test_failures,
                      test_configurations,
                      test_invalid_module_tables,
                      test_abi_negotiation,
                      test_legacy_api_prefix,
                      test_input_callback,
                      test_script_communication,
                      test_enable_lifecycle,
                      test_pool_lifecycle,
                      test_event_after_entity_change,
                      test_event_diagnostic_sender,
                      test_enable_failures,
                      test_phase_schedule,
                      test_transform_commands,
                      test_async_deactivation,
                      test_object_references,
                      test_collision_dispatch})
    {
        const int result = test();
        if (result)
            return result;
        // 正常終了、登録失敗、例外、無効化のいずれでも System 破棄後に Record を残さない
        const auto stats = cue::cpu_memory_statistics(cue::CpuMemoryUse::Script);
        CUE_RUNTIME_SCRIPT_CHECK(stats.allocatedBytes == 0 && stats.pendingBytes == 0);
    }
    CUE_RUNTIME_SCRIPT_CHECK(cue::cpu_memory_statistics(cue::CpuMemoryUse::Script).peakAllocatedBytes > 0);
    return 0;
}

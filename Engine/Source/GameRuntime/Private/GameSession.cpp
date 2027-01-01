#include <GameRuntime/GameSession.h>

#include <algorithm>
#include <new>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include <Assets/EffectAsset.h>
#include <Assets/ResourceManager.h>
#include <Foundation/ScopedFlag.h>
#include <GameRuntime/EffectAudio.h>
#include <Jobs/JobSystem.h>
#include <Physics/PhysicsSystem.h>
#include <Profiler/CpuZone.h>
#include <Profiler/TracyProfiling.h>
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/CameraRailSystem.h>
#include <Runtime/World.h>
#include <Scene/Scene.h>
#include <Scene/SceneObjectKey.h>
#include <SceneRuntime/GameUiLayout.h>
#include <SceneRuntime/RenderSceneExtraction.h>
#include <SceneRuntime/SceneInstantiation.h>

#include "GameAnimation.h"
#include "GameNavigation.h"
#include "GameTimelines.h"
#include "SceneStreaming.h"
#include "TimelinePlayback.h"

namespace cue
{
namespace
{
/// @brief 同じ World の ScriptSystem を借用し、物理と接触通知を終えてから LateUpdate を送る
class LateScriptSystem final : public WorldSystem
{
  public:
    /// @brief 先に登録された ScriptSystem はこの System の停止まで World が所有する
    explicit LateScriptSystem(ScriptSystem &a_scripts) : m_scripts(a_scripts) {}

    /// @brief 物理の書き戻しより後に実行する
    [[nodiscard]] WorldSystemDesc describe() const override
    {
        WorldSystemDesc desc;
        desc.id = "cue.script.late";
        desc.phase = WorldSystemPhase::PostUpdate;
        desc.after = {"cue.physics"};
        return desc;
    }

    /// @brief 同一の固定 Tick に一度だけ配送する
    [[nodiscard]] Result<void> update(World &a_world, const WorldUpdateContext &) override
    {
        return m_scripts.dispatch_late_update(a_world);
    }

  private:
    ScriptSystem &m_scripts;
};

/// @brief セーブを使わないゲームでは保存先を作らず、作成失敗もゲーム起動を妨げない
class SessionSaves final : public IScriptSaveStorage
{
  public:
    /// @brief FileSystem は Host が所有し、Session の全 Callback より長く生存する
    explicit SessionSaves(GameSaveConfig a_config) : m_config(std::move(a_config)) {}

    /// @brief 現在の Project 内の保存済み番号だけを返す
    Result<std::vector<std::uint32_t>> list() override
    {
        return access([](SaveSlots &a_slots) { return a_slots.list(); });
    }

    /// @brief 未保存と入出力エラーを分離して返す
    Result<std::optional<std::vector<std::byte>>> load(std::uint32_t a_slot) override
    {
        return access([&](SaveSlots &a_slots) { return a_slots.load_if_saved(a_slot); });
    }

    /// @brief 置換後の永続化確認結果だけを Script に公開する
    Result<bool> save(std::uint32_t a_slot, std::span<const std::byte> a_data) override
    {
        auto result = access([&](SaveSlots &a_slots) { return a_slots.save(a_slot, a_data); });
        return result.has_value() ? Result<bool>::success(result.try_value()->isDurabilityConfirmed)
                                  : Result<bool>::failure(*result.try_error());
    }

    /// @brief 指定された番号だけを削除する
    Result<bool> remove(std::uint32_t a_slot) override
    {
        return access([&](SaveSlots &a_slots) { return a_slots.remove(a_slot); });
    }

    /// @brief セーブと同じユーザー・Project・実行環境を境界にして、別ファイルの入力設定を操作する
    Result<void> input_profile(InputProfileOperation a_operation, std::uint32_t a_player,
                               const InputActionMap &a_defaults, InputActionMap &a_current) override
    {
        return access([&](SaveSlots &a_slots)
        { return a_slots.input_profile(a_operation, a_player, a_defaults, a_current); });
    }

  private:
    /// @brief 初回操作で保存先を確定し、失敗時は次の呼出しで再試行する
    template <typename Callback>
    auto access(Callback a_callback) -> decltype(a_callback(std::declval<SaveSlots &>()))
    {
        if (!m_slots)
        {
            auto slots = SaveSlots::create(*m_config.files, m_config.projectId, {}, SaveSlots::k_defaultMaxBytes,
                                           m_config.domain);
            if (!slots.has_value())
            {
                return decltype(a_callback(*m_slots))::failure(*slots.try_error());
            }
            m_slots.emplace(slots.take_value());
        }
        return a_callback(*m_slots);
    }

    GameSaveConfig m_config;
    std::optional<SaveSlots> m_slots;
};
} // namespace

GameSession::GameSession(CreateToken, std::unique_ptr<World> a_world, SceneInstanceHandle a_instance,
                         ScriptSystem *a_scripts, std::unique_ptr<SceneStreaming> a_scenes,
                         std::optional<RenderAmbientLight> a_ambientLight, std::unique_ptr<IAudioSystem> a_audio) noexcept
    : m_owner(std::this_thread::get_id()), m_audio(std::move(a_audio)), m_scenes(std::move(a_scenes)), m_world(std::move(a_world)),
      m_instance(a_instance), m_scripts(a_scripts), m_ambientLight(a_ambientLight)
{
}

GameSession::~GameSession()
{
    try
    {
        auto stopped = shutdown();
        (void)stopped;
    }
    catch (...)
    {
        // 明示 shutdown が診断を返す。破棄時の診断値確保失敗でも World の RAII は維持する
    }
}

Result<std::unique_ptr<GameSession>> GameSession::create(const Scene &a_scene,
                                                         std::unique_ptr<RuntimeGameModule> a_module,
                                                         scriptDiagnosticCallback a_report, ResourceManager *a_assets,
                                                         SceneLoadingConfig a_scenes, InputActionMap a_inputActions,
                                                         std::unique_ptr<IAudioSystem> a_audio,
                                                         ScriptDisplayState *a_display, GameSaveConfig a_saves)
{
    using SessionResult = Result<std::unique_ptr<GameSession>>;
    try
    {
        std::unique_ptr<SceneStreaming> scenes;
        // Asset Manager のない実行環境でも、起動 Scene の演出を実体ごとに所有する
        auto timelines = std::make_unique<GameTimelines>();
        auto prepared = timelines->initialize(a_scene);
        if (!prepared.has_value())
        {
            return SessionResult::failure(*prepared.try_error());
        }
        auto *jobs = a_scenes.jobs;
        auto *bindingJobs = a_scenes.parallelScriptBindings ? jobs : nullptr;
        auto physicsSettings = a_scenes.physics;
        const auto workers = a_scenes.jobs ? a_scenes.jobs->worker_count() : 0u;
        const auto threads = std::thread::hardware_concurrency();
        // 呼出 Thread と稼働中の Job を除いた枠だけを物理専用 Worker に割り当てる
        const auto reserved = (std::max)(2u, workers + 1u);
        const bool inlineJobs = a_scenes.jobs && !workers;
        physicsSettings.maxWorkers = (std::min)(physicsSettings.maxWorkers,
            !inlineJobs && threads > reserved ? threads - reserved : 0u);
        const bool reducedPhysics = physicsSettings.maxWorkers < a_scenes.physics.maxWorkers;
        auto created = World::create();
        if (!created.has_value())
        {
            return SessionResult::failure(*created.try_error());
        }
        auto world = created.take_value();
        auto instance = instantiate_scene(a_scene, *world);
        if (!instance.has_value())
        {
            return SessionResult::failure(*instance.try_error());
        }
        if (a_assets != nullptr)
        {
            // Play 側も World の初期化前に今回の Table を固定する
            auto tables = a_assets->preload_tables();
            if (!tables.has_value())
            {
                return SessionResult::failure(std::move(*tables.try_error()));
            }
            // Editor が描画資源を所有する Play では、移動制御と経路に使う Model だけを起動時に解決する
            if (a_scenes.hasPlayInspector && a_scenes.startupModels.empty())
            {
                std::set<std::string_view> requested;
                for (const auto &object : a_scene.descriptor().objects)
                {
                    const bool navigationMesh = object.navigation && object.navigation->isEnabled &&
                        object.navigation->source != NavigationSource::Box &&
                        object.navigation->role != NavigationRole::Agent && object.navigation->role != NavigationRole::Link;
                    if (!object.mesh || (!navigationMesh && !object.mesh->locomotion && !object.mesh->controller &&
                        object.mesh->animationMarkers.empty() &&
                        !(object.mesh->animation && (object.mesh->animation->layers || object.mesh->animation->rig))) ||
                        !requested.insert(object.mesh->assetId).second)
                    {
                        continue;
                    }
                    const auto id = AssetId::parse(object.mesh->assetId, AssetKind::Model);
                    if (!id.has_value())
                    {
                        continue;
                    }
                    auto model = a_assets->load_model(*id.try_value());
                    if (model.has_value())
                    {
                        a_scenes.startupModels.push_back(model.take_value());
                    }
                    else if (a_report)
                    {
                        a_report({1, "Play.model: Model が取得できず、経路または Animation の Clip 長を確認できません"});
                    }
                }
            }
            scenes = std::make_unique<SceneStreaming>(*a_assets, *instance.try_value(), std::move(a_scenes));
        }
        auto attached = attach_scene_scripts(a_scene, *world, *instance.try_value());
        if (!attached.has_value())
        {
            return SessionResult::failure(*attached.try_error());
        }
        // Script から Audio Backend を直接触らず、実行 Session の SFX と Mixer 操作に変換する
        ScriptAudioServices audioServices{
            [audio = a_audio.get()](std::string_view a_clipId, float a_volume)
            { return audio ? audio->play(a_clipId, AudioBus::Sfx, false, a_volume) : Result<void>::success(); },
            [audio = a_audio.get()](ScriptAudioBus a_bus, float a_volume)
            { return audio ? audio->set_volume(static_cast<AudioBus>(a_bus), a_volume) : Result<void>::success(); },
            [audio = a_audio.get()](std::string_view a_clipId, float a_volume, std::stop_token a_owner)
            { return audio ? audio->play_sfx(a_clipId, a_volume, std::move(a_owner)) : Result<void>::success(); },
        };
        std::unique_ptr<IScriptSaveStorage> saves;
        if (a_saves.files)
        {
            saves = std::make_unique<SessionSaves>(std::move(a_saves));
        }
        auto services = scenes ? scenes->services() : ScriptSceneServices{};
        services.timeline = [startup = *instance.try_value(), initial = timelines.get(), streaming = scenes.get()](
            SceneInstanceHandle a_owner, std::string_view a_id, std::uint32_t a_operation, double a_value, bool a_loop)
        {
            auto *players = a_owner == startup && (!streaming || streaming->has_startup()) ? initial
                            : streaming ? streaming->timelines(a_owner) : nullptr;
            if (!players)
            {
                return Result<CueScriptTimelineInfo>::failure({ErrorCategory::InvalidState, "Timeline.scene"});
            }
            return players->control(a_id, a_operation, a_value, a_loop);
        };
        auto createdSystem = ScriptSystem::create(std::move(a_module), a_report, a_assets, std::move(services),
                                                  std::move(a_inputActions), std::move(audioServices), a_display,
                                                  std::move(saves), bindingJobs);
        if (!createdSystem.has_value())
        {
            return SessionResult::failure(*createdSystem.try_error());
        }
        // Play と製品 App で同じ固定 Tick の姿勢を Script の照準計算と描画に渡す
        auto rails = world->add_system(std::make_unique<CameraRailSystem>());
        if (!rails.has_value())
        {
            return SessionResult::failure(*rails.try_error());
        }
        auto *scripts = createdSystem.try_value()->get();
        auto added = world->add_system(createdSystem.take_value());
        if (!added.has_value())
        {
            return SessionResult::failure(*added.try_error());
        }
        // Script System は同じ World が所有し、Physics の PostUpdate まで生存する
        auto physics = create_physics_system([scripts](World &a_world, std::span<const CollisionEvent> a_events)
                                             { return scripts->dispatch_collision_events(a_world, a_events); },
                                             a_assets, physicsSettings);
        if (reducedPhysics)
        {
            scripts->warn("GameSession.physics: CPU の空き枠に合わせて物理 Worker 数を削減しました");
        }
        if (!physics.has_value())
        {
            return SessionResult::failure(*physics.try_error());
        }
        // 両 System は同じ World に所有され、停止まで互いの公開窓口だけを借用する
        auto *simulation = physics.try_value()->get();
        scripts->set_physics_services({
            [simulation](World &a_world, const PhysicsRay &a_ray) { return simulation->raycast(a_world, a_ray); },
            [simulation](World &a_world, EntityHandle a_entity, math::float3 a_force)
            { return simulation->add_force(a_world, a_entity, a_force); },
            [simulation](World &a_world, EntityHandle a_entity, math::float3 a_impulse)
            { return simulation->add_impulse(a_world, a_entity, a_impulse); },
            [simulation](World &a_world, const PhysicsShapeCast &a_cast)
            { return simulation->cast_shape(a_world, a_cast); },
            [simulation](World &a_world, const PhysicsBoxOverlap &a_overlap)
            { return simulation->overlap_box(a_world, a_overlap); },
        });
        auto navigation = world->add_system(std::make_unique<GameNavigation>(
            jobs, scenes.get(), *instance.try_value(), a_scene.descriptor().navigationBake));
        if (!navigation.has_value())
        {
            return SessionResult::failure(*navigation.try_error());
        }
        auto animation = std::make_unique<GameAnimation>(scenes.get(), *simulation, *scripts);
        auto *animationSystem = animation.get();
        auto addedAnimation = world->add_system(std::move(animation));
        if (!addedAnimation.has_value())
        {
            return SessionResult::failure(*addedAnimation.try_error());
        }
        auto addedPhysics = world->add_system(physics.take_value());
        if (!addedPhysics.has_value())
        {
            return SessionResult::failure(*addedPhysics.try_error());
        }
        auto addedLate = world->add_system(std::make_unique<LateScriptSystem>(*scripts));
        if (!addedLate.has_value())
        {
            return SessionResult::failure(*addedLate.try_error());
        }
        auto initialized = world->initialize();
        if (!initialized.has_value())
        {
            return SessionResult::failure(*initialized.try_error());
        }
        std::optional<RenderAmbientLight> ambientLight;
        if (const auto &ambient = a_scene.descriptor().ambientLight)
        {
            ambientLight = RenderAmbientLight{ambient->color, ambient->intensity};
        }
        auto session = std::make_unique<GameSession>(CreateToken{}, std::move(world), *instance.try_value(), scripts,
                                                      std::move(scenes), ambientLight, std::move(a_audio));
        session->m_audioScene.mixer = a_scene.descriptor().audioMixer;
        session->sync_audio();
        session->m_animation = animationSystem;
        session->m_timelines = std::move(timelines);
        session->m_timelinePlayback = std::make_unique<TimelinePlayback>(
            *session->m_world, *scripts, session->m_scenes.get(), session->m_audio.get());
        return SessionResult::success(std::move(session));
    }
    catch (...)
    {
        return SessionResult::failure({ErrorCategory::Fatal, "GameSession.create.exception"});
    }
}

Result<void> GameSession::check_running() const
{
    if (std::this_thread::get_id() != m_owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "GameSession.owner_thread"});
    }
    if (m_isBusy || m_isStopped || !m_world)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GameSession.lifecycle"});
    }
    if (m_failure)
    {
        return Result<void>::failure(*m_failure);
    }
    return Result<void>::success();
}

Result<void> GameSession::update(std::chrono::nanoseconds a_deltaTime, const GameInputFrame &a_input)
{
    auto access = check_running();
    if (!access.has_value())
    {
        return access;
    }
    ScopedFlag busy(m_isBusy);
    auto result = advance_tick(a_deltaTime, a_input);
    if (result.has_value() && m_scenes && tracy_is_connected())
    {
        m_scenes->trace_pool_work(m_completedTicks);
    }
    return result;
}

Result<void> GameSession::advance_tick(std::chrono::nanoseconds a_deltaTime, const GameInputFrame &a_input)
{
    CUE_PROFILE_ZONE(tickZone, "GameSession.Update");
    if (m_scenes)
    {
        auto advanced = m_scenes->advance(*m_world, *m_scripts);
        if (!advanced.has_value())
        {
            m_failure = *advanced.try_error();
            return advanced;
        }
    }
    // Script が再生・再開した Tick には直前の経過時間を重ねない
    const auto seconds = (std::max)(std::chrono::duration<double>(a_deltaTime).count(), 0.0);
    if (m_scenes && !m_scenes->has_startup())
    {
        m_timelines.reset();
    }
    auto advanced = m_timelines ? m_timelines->advance(seconds) : Result<void>::success();
    if (advanced.has_value() && m_scenes)
    {
        advanced = m_scenes->advance_timelines(seconds);
    }
    if (advanced.has_value())
    {
        advanced = m_timelinePlayback->prepare(m_instance, m_timelines.get());
    }
    if (!advanced.has_value())
    {
        m_failure = *advanced.try_error();
        return advanced;
    }
    // 同じ Tick 内に移動しても、押下位置と Hover 位置で独立に最前面のボタンを判定する
    const auto scriptWidgets = m_scripts->game_ui();
    const auto isCovered = [scriptWidgets](float a_x, float a_y)
    {
        return std::ranges::any_of(scriptWidgets, [=](const GameUiWidget &a_widget)
        { return hit_game_ui_button(a_widget, a_x, a_y); });
    };
    auto authoredInput = a_input;
    // 解放と次の押下が同じ Tick に届いても、以前の Slider へ新しい操作を渡さない
    if (a_input.was_pressed(GameMouseButton::Left))
    {
        m_gameUiCapture.reset();
    }
    if (!m_gameUiCapture)
    {
        authoredInput.hasPointer = a_input.hasPointer && !isCovered(a_input.pointerX, a_input.pointerY);
        authoredInput.hasPointerPress =
            a_input.hasPointerPress && !isCovered(a_input.pointerPressX, a_input.pointerPressY);
    }
    std::size_t requestedWidgets = 0;
    auto ui = update_game_ui(*m_world, authoredInput, m_gameUiCapture, &requestedWidgets, &m_gameUiFocus);
    if (!ui.has_value())
    {
        m_failure = *ui.try_error();
        return Result<void>::failure(*m_failure);
    }
    // Scene 配置済みの UI を優先し、Script の超過要素は登録時点で入力対象外にする
    m_scripts->set_game_ui_capacity(k_maxGameUiWidgets - (std::min)(requestedWidgets, k_maxGameUiWidgets));
    auto gameInput = a_input;
    m_gameUiFocus.filter(gameInput);
    m_scripts->set_input_frame(gameInput, *ui.try_value());
    auto updated = m_world->update(a_deltaTime);
    m_scripts->set_input_frame({});
    if (!updated.has_value())
    {
        if (updated.try_error()->operation == "Physics.Jolt.update" ||
            updated.try_error()->operation == "Physics.body_capacity")
        {
            m_scripts->warn("GameSession.physics: 物理更新に失敗しました。Body、Pair、接触数の容量を確認してください");
        }
        m_failure = *updated.try_error();
        return updated;
    }
    const bool overflow = requestedWidgets > k_maxGameUiWidgets || m_scripts->skipped_game_ui() != 0;
    if (overflow && !m_warnedUiCapacity)
    {
        m_scripts->warn("GameSession.game_ui.capacity: UI の表示枠を超えた要素は描画と入力から除外しました");
    }
    m_warnedUiCapacity = overflow;
    // Script の実行中に World の構成を変えず、同一 Tick の描画と発音に反映する
    auto dispatched = m_timelinePlayback->dispatch(m_instance, m_timelines.get());
    if (!dispatched.has_value())
    {
        m_failure = *dispatched.try_error();
        return dispatched;
    }
    // Effect は Script/Physics の確定後の Tick 時間だけ進め、失敗した更新を描画に反映しない
    auto effects = advance_effects(seconds);
    if (!effects.has_value())
    {
        m_failure = *effects.try_error();
        return effects;
    }
    if (m_animation)
    {
        auto grounded = m_animation->ground_feet(*m_world, seconds);
        if (!grounded.has_value())
        {
            m_failure = *grounded.try_error();
            return grounded;
        }
    }
    sync_audio();
    m_animationTimeSeconds += seconds;
    ++m_completedTicks;
    return Result<void>::success();
}

Result<void> GameSession::trigger_effect_audio(EntityHandle a_entity, std::string_view a_assetId, double a_before,
                                               double a_after)
{
    const auto nodes = m_scenes->effect_nodes(a_assetId);
    if (!nodes.has_value())
    {
        return Result<void>::failure(*nodes.try_error());
    }
    return emit_effect_audio(*nodes.try_value(), {a_before, a_after},
        [this](std::string_view a_id) { return m_scenes->effect_nodes(a_id); },
        [this, a_entity](std::string_view a_id, float a_gain)
        {
            if (m_timelinePlayback->play_effect_audio(a_entity, a_id, a_gain))
            {
                return;
            }
            auto owner = m_world->pool_stop_token(a_entity);
            const auto played = owner.has_value() ? m_audio->play_sfx(a_id, a_gain, owner.take_value())
                                                  : Result<void>::failure(*owner.try_error());
            if (!played.has_value() && !m_warnedEffectAudio)
            {
                m_scripts->warn(played.try_error()->operation);
                m_warnedEffectAudio = true;
            }
        });
}

Result<SceneRenderSnapshot> GameSession::snapshot(bool a_includeObjectIds)
{
    auto access = check_running();
    if (!access.has_value())
    {
        return Result<SceneRenderSnapshot>::failure(*access.try_error());
    }
    ScopedFlag busy(m_isBusy);
    effectEmitterResolver resolveEffect;
    if (m_scenes)
    {
        resolveEffect = [this](std::string_view a_assetId) { return m_scenes->effect_nodes(a_assetId); };
    }
    auto snapshot = extract_render_scene(*m_world, a_includeObjectIds, SceneCameraSource::Main, m_instance,
                                         std::nullopt, resolveEffect, [this](SceneInstanceHandle a_instance)
                                         { return m_scenes ? m_scenes->inspect_ticket(a_instance) : 0; });
    if (!snapshot.has_value())
    {
        m_failure = *snapshot.try_error();
        return snapshot;
    }
    const bool effectOverflow = snapshot.try_value()->skippedEffectEmitters != 0;
    if (effectOverflow && !m_warnedEffectCapacity)
    {
        m_scripts->warn("GameSession.effect.capacity: 粒子数または発生器数の予算を超えた発生器は描画しません");
    }
    m_warnedEffectCapacity = effectOverflow;
    snapshot.try_value()->ambientLight = has_startup_scene() ? m_ambientLight : m_scenes->fallback_ambient();
    snapshot.try_value()->animationTimeSeconds = m_animationTimeSeconds;
    // Play IPC と製品 Renderer は同じ Tick の所有 UI を受け取る
    const auto ui = m_scripts->game_ui();
    try
    {
        auto &widgets = snapshot.try_value()->gameUi;
        const auto shapes = m_scripts->game_ui_shapes();
        snapshot.try_value()->gameUiShapes.assign(shapes.begin(), shapes.end());
        // 更新中の Entity 有効化で予約数が変化しても、IPC の上限を超えない
        const auto available = k_maxGameUiWidgets - (std::min)(k_maxGameUiWidgets, widgets.size());
        if (ui.size() > available && !m_warnedUiCapacity)
        {
            m_scripts->warn("GameSession.game_ui.capacity: UI の表示枠を超えた要素を省略しました");
            m_warnedUiCapacity = true;
        }
        const auto visible = ui.first((std::min)(available, ui.size()));
        widgets.insert(widgets.begin(), visible.begin(), visible.end());
    }
    catch (...)
    {
        m_failure = Error{ErrorCategory::PlatformFailure, "GameSession.game_ui.snapshot"};
        return Result<SceneRenderSnapshot>::failure(*m_failure);
    }
    return snapshot;
}

Result<EntityHandle> GameSession::resolve_play_entity(std::string_view a_objectId) const
{
    const auto key = parse_scene_object_key(a_objectId);
    if (!key)
    {
        return Result<EntityHandle>::failure({ErrorCategory::InvalidArgument, "GameSession.object_key"});
    }
    if (!key->ticket)
    {
        return m_world->find_by_id(m_instance, key->objectId);
    }
    const auto instance = m_scenes ? m_scenes->inspect_instance(key->ticket) : std::nullopt;
    if (!instance)
    {
        return Result<EntityHandle>::failure({ErrorCategory::InvalidState, "GameSession.scene_expired"});
    }
    return m_world->find_by_id(*instance, key->objectId);
}

Result<void> GameSession::set_property(std::string_view a_objectId, std::string_view a_instanceId,
                                       const ScriptPropertyValue &a_value)
{
    auto access = check_running();
    if (!access.has_value())
    {
        return access;
    }
    ScopedFlag busy(m_isBusy);
    auto entity = resolve_play_entity(a_objectId);
    if (!entity.has_value())
    {
        return Result<void>::failure(*entity.try_error());
    }
    bool startedSetter = false;
    auto changed = m_scripts->set_property(*m_world, *entity.try_value(), a_instanceId, a_value, &startedSetter);
    if (!changed.has_value() && startedSetter)
    {
        m_failure = *changed.try_error();
    }
    return changed;
}

Result<void> GameSession::reload_scripts(std::unique_ptr<RuntimeGameModule> a_module)
{
    auto access = check_running();
    if (!access.has_value())
        return access;
    ScopedFlag busy(m_isBusy);
    return m_scripts->reload(*m_world, std::move(a_module));
}

Result<void> GameSession::shutdown()
{
    if (std::this_thread::get_id() != m_owner)
    {
        return Result<void>::failure({ErrorCategory::WrongThread, "GameSession.owner_thread"});
    }
    if (m_isBusy)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GameSession.shutdown.reentry"});
    }
    if (m_isStopped)
    {
        return m_failure ? Result<void>::failure(*m_failure) : Result<void>::success();
    }
    ScopedFlag busy(m_isBusy);
    if (!m_failure)
    {
        auto ended = SceneStreaming::end_effects(*m_world, *m_scripts);
        if (!ended.has_value())
        {
            m_failure = *ended.try_error();
        }
    }
    if (m_timelinePlayback)
    {
        m_timelinePlayback->shutdown();
        m_timelinePlayback.reset();
    }
    auto stopped = m_world->shutdown();
    if (!stopped.has_value() && !m_failure)
    {
        m_failure = *stopped.try_error();
    }
    m_isStopped = true;
    m_scripts = nullptr;
    m_world.reset();
    m_timelines.reset();
    m_audio.reset();
    m_scenes.reset();
    return m_failure ? Result<void>::failure(*m_failure) : Result<void>::success();
}

std::uint64_t GameSession::completed_ticks() const noexcept
{
    return m_completedTicks;
}
Result<TransformComponent *> GameSession::find_transform(std::string_view a_objectId) const
{
    using TransformResult = Result<TransformComponent *>;
    auto access = check_running();
    if (!access.has_value())
    {
        return TransformResult::failure(*access.try_error());
    }
    auto entity = resolve_play_entity(a_objectId);
    if (!entity.has_value())
    {
        return TransformResult::failure(*entity.try_error());
    }
    return m_world->get_component<TransformComponent>(*entity.try_value());
}

Result<math::floatTransform> GameSession::read_transform(std::string_view a_objectId) const
{
    using TransformResult = Result<math::floatTransform>;
    auto transform = find_transform(a_objectId);
    if (!transform.has_value())
    {
        return TransformResult::failure(*transform.try_error());
    }
    return TransformResult::success((*transform.try_value())->local());
}

Result<void> GameSession::set_transform(std::string_view a_objectId, const math::floatTransform &a_value)
{
    auto transform = find_transform(a_objectId);
    if (!transform.has_value())
    {
        return Result<void>::failure(*transform.try_error());
    }
    return (*transform.try_value())->set_local(a_value);
}

std::shared_ptr<const TextureResource> GameSession::sprite(std::string_view a_id) const noexcept
{
    return m_scenes ? m_scenes->sprite(a_id) : nullptr;
}

bool GameSession::has_startup_scene() const noexcept
{
    return !m_isStopped && (!m_scenes || m_scenes->has_startup());
}

std::vector<LoadedSceneView> GameSession::loaded_scenes() const
{
    return m_scenes ? m_scenes->loaded_scenes() : std::vector<LoadedSceneView>{};
}

const SceneSkyboxView *GameSession::active_streamed_skybox() const noexcept
{
    return m_scenes ? m_scenes->active_skybox() : nullptr;
}

bool GameSession::is_running() const noexcept
{
    return std::this_thread::get_id() == m_owner && !m_isStopped && !m_isBusy && !m_failure && m_world;
}
} // namespace cue

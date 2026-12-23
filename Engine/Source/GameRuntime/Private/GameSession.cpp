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
#include <Runtime/Components/EffectComponent.h>
#include <Runtime/Components/MeshRendererComponent.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Scene.h>
#include <SceneRuntime/GameUiLayout.h>
#include <SceneRuntime/RenderSceneExtraction.h>
#include <SceneRuntime/SceneInstantiation.h>

#include "GameAnimation.h"
#include "SceneStreaming.h"

namespace cue
{
GameSession::GameSession(CreateToken, std::unique_ptr<World> a_world, SceneInstanceHandle a_instance,
                         ScriptSystem *a_scripts, std::unique_ptr<SceneStreaming> a_scenes,
                         std::optional<RenderAmbientLight> a_ambientLight, std::unique_ptr<IAudioSystem> a_audio,
                         ResourceManager *a_assets) noexcept
    : m_owner(std::this_thread::get_id()), m_audio(std::move(a_audio)), m_scenes(std::move(a_scenes)), m_world(std::move(a_world)),
      m_instance(a_instance), m_scripts(a_scripts), m_ambientLight(a_ambientLight), m_assets(a_assets)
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
                                                         ScriptDisplayState *a_display)
{
    using SessionResult = Result<std::unique_ptr<GameSession>>;
    try
    {
        std::unique_ptr<SceneStreaming> scenes;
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
            // Editor が描画資源を所有する Play では、移動制御に必要な Model だけを起動時に解決する
            if (a_scenes.hasPlayInspector && a_scenes.startupModels.empty())
            {
                std::set<std::string_view> requested;
                for (const auto &object : a_scene.descriptor().objects)
                {
                    if (!object.mesh || (!object.mesh->locomotion && object.mesh->animationMarkers.empty() &&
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
                        a_report(1, "Play.animation: Model が取得できず、移動制御とイベントの Clip 長を確認できません");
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
        };
        auto createdSystem = ScriptSystem::create(std::move(a_module), a_report, a_assets,
                                                  scenes ? scenes->services() : ScriptSceneServices{},
                                                  std::move(a_inputActions), std::move(audioServices), a_display);
        if (!createdSystem.has_value())
        {
            return SessionResult::failure(*createdSystem.try_error());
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
        bool hasStartupAudio = false;
        if (a_audio)
        {
            // Script が保存済み Mixer 音量を適用してから、起動 Scene の Audio Source を再生する
            for (const auto &object : a_scene.descriptor().objects)
            {
                const auto &source = object.audioSource;
                if (!source || !source->playOnStart || source->clipAssetId.empty())
                {
                    continue;
                }
                auto entity = world->find_by_id(*instance.try_value(), object.objectId);
                if (!entity.has_value())
                {
                    continue;
                }
                auto active = world->is_active(*entity.try_value());
                if (!active.has_value() || !*active.try_value())
                {
                    continue;
                }
                auto played = a_audio->play(source->clipAssetId, AudioBus::Bgm, source->isLooping, source->volume);
                hasStartupAudio |= played.has_value() && a_audio->has_output();
                if (!played.has_value() && a_report)
                {
                    a_report(1, played.try_error()->operation);
                }
            }
        }
        auto session = std::make_unique<GameSession>(CreateToken{}, std::move(world), *instance.try_value(), scripts,
                                                      std::move(scenes), ambientLight, std::move(a_audio), a_assets);
        session->m_hasStartupAudio = hasStartupAudio;
        session->m_animation = animationSystem;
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
    if (m_scenes)
    {
        auto advanced = m_scenes->advance(*m_world, *m_scripts);
        if (!advanced.has_value())
        {
            m_failure = *advanced.try_error();
            return advanced;
        }
        if (m_hasStartupAudio && !m_scenes->has_startup())
        {
            m_scripts->warn("GameSession.audio: 起動 Scene の BGM は Scene ごとの停止に未対応のため再生が継続する場合があります");
            m_hasStartupAudio = false;
        }
    }
    // その更新で実行される Script へ値を共有し、停止 Callback に古い押下や移動を渡さない
    auto scriptInput = a_input;
    const auto scriptWidgets = m_scripts->game_ui();
    const float x = a_input.hasPointerPress ? a_input.pointerPressX : a_input.pointerX;
    const float y = a_input.hasPointerPress ? a_input.pointerPressY : a_input.pointerY;
    const auto front = std::ranges::find_if(scriptWidgets, [x, y](const GameUiWidget &a_widget)
    {
        return hit_game_ui_button(a_widget, x, y);
    });
    auto authoredInput = a_input;
    if (front != scriptWidgets.end() && !m_gameUiCapture)
    {
        authoredInput.hasPointer = false;
        authoredInput.hasPointerPress = false;
    }
    std::size_t requestedWidgets = 0;
    auto ui = update_game_ui(*m_world, authoredInput, m_gameUiCapture, &requestedWidgets);
    if (!ui.has_value())
    {
        m_failure = *ui.try_error();
        return Result<void>::failure(*m_failure);
    }
    if (*ui.try_value())
    {
        scriptInput.hasPointerPress = false;
        scriptInput.buttons[static_cast<std::size_t>(GameMouseButton::Left)] = 0;
    }
    // Scene 配置済みの UI を優先し、Script の超過要素は登録時点で入力対象外にする
    m_scripts->set_game_ui_capacity(k_maxGameUiWidgets - (std::min)(requestedWidgets, k_maxGameUiWidgets));
    m_scripts->set_input_frame(scriptInput);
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
    // Effect は Script/Physics の確定後の Tick 時間だけ進め、失敗した更新を描画に反映しない
    const auto seconds = (std::max)(std::chrono::duration<double>(a_deltaTime).count(), 0.0);
    auto effects = m_world->for_each<EffectComponent>([this, seconds](EntityHandle, EffectComponent &a_effect)
    {
        if (a_effect.playOnStart && !a_effect.isPaused && a_effect.speed > 0.0f)
        {
            // 長時間のループでも短い放出間隔を失わないよう、経過時間を Double で積算する
            const double before = a_effect.hasPendingStart ? -1.0 : a_effect.ageSeconds;
            a_effect.ageSeconds += seconds * a_effect.speed;
            a_effect.hasPendingStart = false;
            // Snapshot の複数回取得で同じ音が重ならないよう、更新境界でだけ再生要求を発行する
            if (m_assets && m_audio && m_audio->has_output() && !a_effect.effectAssetId.empty() &&
                a_effect.ageSeconds > before)
            {
                return trigger_effect_audio(a_effect.effectAssetId, before, a_effect.ageSeconds);
            }
        }
        return Result<void>::success();
    });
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
    m_animationTimeSeconds += seconds;
    ++m_completedTicks;
    return Result<void>::success();
}

Result<void> GameSession::trigger_effect_audio(std::string_view a_assetId, double a_before, double a_after)
{
    const auto nodes = effect_nodes(a_assetId);
    if (!nodes.has_value())
    {
        return Result<void>::failure(*nodes.try_error());
    }
    return emit_effect_audio(*nodes.try_value(), {a_before, a_after},
        [this](std::string_view a_id) { return effect_nodes(a_id); },
        [this](std::string_view a_id, float a_gain)
        {
            const auto played = m_audio->play(a_id, AudioBus::Sfx, false, a_gain);
            if (!played.has_value() && !m_warnedEffectAudio)
            {
                m_scripts->warn(played.try_error()->operation);
                m_warnedEffectAudio = true;
            }
        });
}

Result<std::span<const EffectEmitterDesc>> GameSession::effect_nodes(std::string_view a_assetId)
{
    using effectResult = Result<std::span<const EffectEmitterDesc>>;
    if (m_scenes)
    {
        if (const auto *resource = m_scenes->effect(a_assetId))
        {
            return effectResult::success(resource->asset.emitters);
        }
    }
    if (const auto found = m_effectTemplates.find(a_assetId); found != m_effectTemplates.end())
    {
        return effectResult::success(found->second);
    }
    auto resource = m_assets->read_effect(a_assetId);
    if (!resource.has_value())
    {
        return effectResult::failure(*resource.try_error());
    }
    try
    {
        // read_effect が検証した同一世代の子孫を使い、再生中の個別再読込を防ぐ
        for (auto &child : resource.try_value()->childEffects)
        {
            m_effectTemplates.try_emplace(child.asset.assetId, std::move(child.asset.emitters));
        }
        const auto stored = m_effectTemplates.try_emplace(std::string(a_assetId),
                                                          std::move(resource.try_value()->asset.emitters));
        return effectResult::success(stored.first->second);
    }
    catch (const std::bad_alloc &)
    {
        return effectResult::failure({ErrorCategory::PlatformFailure, "GameSession.effect_cache.allocation"});
    }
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
    if (m_assets)
    {
        resolveEffect = [this](std::string_view a_assetId) { return effect_nodes(a_assetId); };
    }
    auto snapshot = extract_render_scene(*m_world, a_includeObjectIds, SceneCameraSource::Main, m_instance,
                                         std::nullopt, resolveEffect);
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

Result<void> GameSession::set_property(std::string_view a_objectId, std::string_view a_instanceId,
                                       const ScriptPropertyValue &a_value)
{
    auto access = check_running();
    if (!access.has_value())
    {
        return access;
    }
    ScopedFlag busy(m_isBusy);
    auto entity = m_world->find_by_id(m_instance, a_objectId);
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
    auto stopped = m_world->shutdown();
    if (!stopped.has_value() && !m_failure)
    {
        m_failure = *stopped.try_error();
    }
    m_isStopped = true;
    m_scripts = nullptr;
    m_world.reset();
    m_audio.reset();
    m_scenes.reset();
    return m_failure ? Result<void>::failure(*m_failure) : Result<void>::success();
}

std::uint64_t GameSession::completed_ticks() const noexcept
{
    return m_completedTicks;
}
Result<math::floatTransform> GameSession::read_transform(std::string_view a_objectId) const
{
    using TransformResult = Result<math::floatTransform>;
    auto access = check_running();
    if (!access.has_value())
    {
        return TransformResult::failure(*access.try_error());
    }
    auto entity = m_world->find_by_id(m_instance, a_objectId);
    if (!entity.has_value())
    {
        return TransformResult::failure(*entity.try_error());
    }
    auto transform = m_world->get_component<TransformComponent>(*entity.try_value());
    if (!transform.has_value())
    {
        return TransformResult::failure(*transform.try_error());
    }
    return TransformResult::success((*transform.try_value())->local());
}

Result<void> GameSession::set_transform(std::string_view a_objectId, const math::floatTransform &a_value)
{
    auto access = check_running();
    if (!access.has_value())
    {
        return access;
    }
    auto entity = m_world->find_by_id(m_instance, a_objectId);
    if (!entity.has_value())
    {
        return Result<void>::failure(*entity.try_error());
    }
    auto transform = m_world->get_component<TransformComponent>(*entity.try_value());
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

bool GameSession::is_running() const noexcept
{
    return std::this_thread::get_id() == m_owner && !m_isStopped && !m_isBusy && !m_failure && m_world;
}
} // namespace cue

#include <GameRuntime/GameSession.h>

#include <span>
#include <utility>

#include <Assets/ResourceManager.h>
#include <Foundation/ScopedFlag.h>
#include <Physics/PhysicsSystem.h>
#include <Runtime/Components/TransformComponent.h>
#include <Runtime/World.h>
#include <Scene/Scene.h>
#include <SceneRuntime/RenderSceneExtraction.h>
#include <SceneRuntime/SceneInstantiation.h>

#include "SceneStreaming.h"

namespace cue
{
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
                                                         std::unique_ptr<IAudioSystem> a_audio)
{
    using SessionResult = Result<std::unique_ptr<GameSession>>;
    try
    {
        std::unique_ptr<SceneStreaming> scenes;
        auto created = World::create();
        if (!created.has_value())
            return SessionResult::failure(*created.try_error());
        auto world = created.take_value();
        auto instance = instantiate_scene(a_scene, *world);
        if (!instance.has_value())
            return SessionResult::failure(*instance.try_error());
        if (a_assets != nullptr)
        {
            // Play 側も World の初期化前に今回の Table を固定する
            auto tables = a_assets->preload_tables();
            if (!tables.has_value())
            {
                return SessionResult::failure(std::move(*tables.try_error()));
            }
            scenes = std::make_unique<SceneStreaming>(*a_assets, *instance.try_value(), std::move(a_scenes));
        }
        auto attached = attach_scene_scripts(a_scene, *world, *instance.try_value());
        if (!attached.has_value())
            return SessionResult::failure(*attached.try_error());
        // Script から Audio Backend を直接触らず、実行 Session の SFX と Mixer 操作に変換する
        ScriptAudioServices audioServices{
            [audio = a_audio.get()](std::string_view a_clipId, float a_volume)
            { return audio ? audio->play(a_clipId, AudioBus::Sfx, false, a_volume) : Result<void>::success(); },
            [audio = a_audio.get()](ScriptAudioBus a_bus, float a_volume)
            { return audio ? audio->set_volume(static_cast<AudioBus>(a_bus), a_volume) : Result<void>::success(); },
        };
        auto createdSystem = ScriptSystem::create(std::move(a_module), a_report, a_assets,
                                                  scenes ? scenes->services() : ScriptSceneServices{},
                                                  std::move(a_inputActions), std::move(audioServices));
        if (!createdSystem.has_value())
            return SessionResult::failure(*createdSystem.try_error());
        auto *scripts = createdSystem.try_value()->get();
        auto added = world->add_system(createdSystem.take_value());
        if (!added.has_value())
            return SessionResult::failure(*added.try_error());
        // Script System は同じ World が所有し、Physics の PostUpdate まで生存する
        auto physics = create_physics_system([scripts](World &a_world, std::span<const CollisionEvent> a_events)
                                             { return scripts->dispatch_collision_events(a_world, a_events); });
        if (!physics.has_value())
        {
            return SessionResult::failure(*physics.try_error());
        }
        auto addedPhysics = world->add_system(physics.take_value());
        if (!addedPhysics.has_value())
        {
            return SessionResult::failure(*addedPhysics.try_error());
        }
        auto initialized = world->initialize();
        if (!initialized.has_value())
            return SessionResult::failure(*initialized.try_error());
        std::optional<RenderAmbientLight> ambientLight;
        if (const auto &ambient = a_scene.descriptor().ambientLight)
        {
            ambientLight = RenderAmbientLight{ambient->color, ambient->intensity};
        }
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
                if (!played.has_value() && a_report)
                {
                    a_report(1, played.try_error()->operation);
                }
            }
        }
        return SessionResult::success(
            std::make_unique<GameSession>(CreateToken{}, std::move(world), *instance.try_value(), scripts,
                                          std::move(scenes), ambientLight, std::move(a_audio)));
    }
    catch (...)
    {
        return SessionResult::failure({ErrorCategory::Fatal, "GameSession.create.exception"});
    }
}

Result<void> GameSession::check_running() const
{
    if (std::this_thread::get_id() != m_owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "GameSession.owner_thread"});
    if (m_isBusy || m_isStopped || !m_world)
        return Result<void>::failure({ErrorCategory::InvalidState, "GameSession.lifecycle"});
    if (m_failure)
        return Result<void>::failure(*m_failure);
    return Result<void>::success();
}

Result<void> GameSession::update(std::chrono::nanoseconds a_deltaTime, const GameInputFrame &a_input)
{
    auto access = check_running();
    if (!access.has_value())
        return access;
    ScopedFlag busy(m_isBusy);
    if (m_scenes)
    {
        auto advanced = m_scenes->advance(*m_world, *m_scripts);
        if (!advanced.has_value())
        {
            m_failure = *advanced.try_error();
            return advanced;
        }
    }
    // その更新で実行される Script へ値を共有し、停止 Callback に古い押下や移動を渡さない
    m_scripts->set_input_frame(a_input);
    auto updated = m_world->update(a_deltaTime);
    m_scripts->set_input_frame({});
    if (!updated.has_value())
    {
        m_failure = *updated.try_error();
        return updated;
    }
    ++m_completedTicks;
    return Result<void>::success();
}

Result<SceneRenderSnapshot> GameSession::snapshot(bool a_includeObjectIds)
{
    auto access = check_running();
    if (!access.has_value())
        return Result<SceneRenderSnapshot>::failure(*access.try_error());
    ScopedFlag busy(m_isBusy);
    auto snapshot = extract_render_scene(*m_world, a_includeObjectIds, SceneCameraSource::Main, m_instance);
    if (!snapshot.has_value())
    {
        m_failure = *snapshot.try_error();
        return snapshot;
    }
    snapshot.try_value()->ambientLight = m_ambientLight;
    // Play IPC と製品 Renderer は同じ Tick の所有 UI を受け取る
    const auto ui = m_scripts->game_ui();
    try
    {
        snapshot.try_value()->gameUi.assign(ui.begin(), ui.end());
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
        return access;
    ScopedFlag busy(m_isBusy);
    auto entity = m_world->find_by_id(m_instance, a_objectId);
    if (!entity.has_value())
        return Result<void>::failure(*entity.try_error());
    auto changed = m_scripts->set_property(*m_world, *entity.try_value(), a_instanceId, a_value);
    if (!changed.has_value())
        m_failure = *changed.try_error();
    return changed;
}

Result<void> GameSession::shutdown()
{
    if (std::this_thread::get_id() != m_owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "GameSession.owner_thread"});
    if (m_isBusy)
        return Result<void>::failure({ErrorCategory::InvalidState, "GameSession.shutdown.reentry"});
    if (m_isStopped)
        return m_failure ? Result<void>::failure(*m_failure) : Result<void>::success();
    ScopedFlag busy(m_isBusy);
    auto stopped = m_world->shutdown();
    if (!stopped.has_value() && !m_failure)
        m_failure = *stopped.try_error();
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
        return TransformResult::failure(*access.try_error());
    auto entity = m_world->find_by_id(m_instance, a_objectId);
    if (!entity.has_value())
        return TransformResult::failure(*entity.try_error());
    auto transform = m_world->get_component<TransformComponent>(*entity.try_value());
    if (!transform.has_value())
        return TransformResult::failure(*transform.try_error());
    return TransformResult::success((*transform.try_value())->local());
}

Result<void> GameSession::set_transform(std::string_view a_objectId, const math::floatTransform &a_value)
{
    auto access = check_running();
    if (!access.has_value())
        return access;
    auto entity = m_world->find_by_id(m_instance, a_objectId);
    if (!entity.has_value())
        return Result<void>::failure(*entity.try_error());
    auto transform = m_world->get_component<TransformComponent>(*entity.try_value());
    if (!transform.has_value())
        return Result<void>::failure(*transform.try_error());
    return (*transform.try_value())->set_local(a_value);
}

bool GameSession::is_running() const noexcept
{
    return std::this_thread::get_id() == m_owner && !m_isStopped && !m_isBusy && !m_failure && m_world;
}
} // namespace cue

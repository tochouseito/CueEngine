#include <atomic>
#include <charconv>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Shell API は Win32 の型宣言後に Include する
#include <shellapi.h>

#include <Assets/AssetCatalog.h>
#include <Assets/DiffuseIbl.h>
#include <Assets/ResourceManager.h>
#include <Assets/SpecularIbl.h>
#include <EngineInstallation/EngineInstallation.h>
#include <Foundation/Uuid.h>
#include <Foundation/Windows/UtfConversion.h>
#include <GameRuntime/GameSession.h>
#include <GameRuntime/GameStartup.h>
#include <Jobs/JobSystem.h>
#include <Platform/Diagnostics.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Profiler/TransferTrace.h>
#include <Runtime/FrameController.h>
#include <Scene/NestedPrefab.h>
#include <Scene/Scene.h>
#include <Scene/SceneObjectKey.h>
#include <SceneRender/SceneHardware.h>
#include <SceneRender/SceneRenderer.h>
#include <ScriptPlay/PlayServer.h>
#include <ScriptRuntime/Windows/WindowsGameModule.h>
#include <WindowsHost/GameFramePolicy.h>
#include <WindowsHost/RuntimeSceneTextures.h>
#include <WindowsHost/SceneAssets.h>
#include <WindowsHost/SessionAudio.h>
#include <WindowsHost/WindowsHost.h>

namespace
{
struct Options final
{
    std::string pipeName;
    cue::Path module;
    std::uint64_t session = 0;
    std::uint32_t maxTicks = 0;
    bool isDescribe = false;
    bool isHeadless = false;
    bool isEmbedded = false;
    bool isDebug = false;
    std::optional<cue::ScriptConfiguration> moduleConfiguration;
    std::optional<cue::Path> contentRoot;
    std::string projectId;
};

/// @brief OS の Command Line 分割を利用し、未知引数・欠損値・重複を拒否する
cue::Result<Options> read_options()
{
    int count = 0;
    auto **arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments)
    {
        return cue::Result<Options>::failure({cue::ErrorCategory::PlatformFailure, "Play.arguments", GetLastError()});
    }
    const auto release = [](wchar_t **a_values) { LocalFree(a_values); };
    std::unique_ptr<wchar_t *, decltype(release)> owned(arguments, release);
    Options options;
    bool hasMaxTicks = false;
    for (int index = 1; index < count; ++index)
    {
        auto argument = cue::utf16_to_utf8(arguments[index]);
        if (!argument.has_value())
        {
            return cue::Result<Options>::failure(*argument.try_error());
        }
        const auto &key = *argument.try_value();
        if (key == "--describe" && !options.isDescribe)
        {
            options.isDescribe = true;
            continue;
        }
        if (key == "--headless" && !options.isHeadless)
        {
            options.isHeadless = true;
            continue;
        }
        if (key == "--embedded" && !options.isEmbedded)
        {
            options.isEmbedded = true;
            continue;
        }
        if (key == "--debug-wait" && !options.isDebug)
        {
            options.isDebug = true;
            continue;
        }
        if (++index >= count)
        {
            return cue::Result<Options>::failure({cue::ErrorCategory::InvalidArgument, "Play.argument_value"});
        }
        auto value = cue::utf16_to_utf8(arguments[index]);
        if (!value.has_value())
        {
            return cue::Result<Options>::failure(*value.try_error());
        }
        const auto &text = *value.try_value();
        if (key == "--pipe" && options.pipeName.empty())
        {
            options.pipeName = text;
        }
        else if (key == "--module" && options.module.is_empty())
        {
            auto module = cue::Path::create(text);
            if (!module.has_value() || !module.try_value()->is_absolute())
            {
                return cue::Result<Options>::failure({cue::ErrorCategory::InvalidArgument, "Play.module_path"});
            }
            options.module = module.take_value();
        }
        else if (key == "--session" && options.session == 0)
        {
            const auto result = std::from_chars(text.data(), text.data() + text.size(), options.session);
            if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !options.session)
            {
                return cue::Result<Options>::failure({cue::ErrorCategory::InvalidArgument, "Play.session"});
            }
        }
        else if (key == "--max-ticks" && !hasMaxTicks)
        {
            const auto result = std::from_chars(text.data(), text.data() + text.size(), options.maxTicks);
            if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !options.maxTicks)
            {
                return cue::Result<Options>::failure({cue::ErrorCategory::InvalidArgument, "Play.max_ticks"});
            }
            hasMaxTicks = true;
        }
        else if (key == "--module-configuration" && !options.moduleConfiguration)
        {
            if (text == "debug")
            {
                options.moduleConfiguration = cue::ScriptConfiguration::Debug;
            }
            else if (text == "development")
            {
                options.moduleConfiguration = cue::ScriptConfiguration::Development;
            }
            else if (text == "release")
            {
                options.moduleConfiguration = cue::ScriptConfiguration::Release;
            }
            else
                return cue::Result<Options>::failure(
                    {cue::ErrorCategory::InvalidArgument, "Play.module_configuration"});
        }
        else if (key == "--project-id" && options.projectId.empty() && cue::is_valid_uuid_text(text))
        {
            options.projectId = text;
        }
        else if (key == "--content-root" && !options.contentRoot)
        {
            auto root = cue::Path::create(text);
            if (!root.has_value() || !root.try_value()->is_absolute())
            {
                return cue::Result<Options>::failure({cue::ErrorCategory::InvalidArgument, "Play.content_root"});
            }
            options.contentRoot = root.take_value();
        }
        else
        {
            return cue::Result<Options>::failure({cue::ErrorCategory::InvalidArgument, "Play.argument"});
        }
    }
    if (options.pipeName.empty() || options.module.is_empty() || !options.session ||
        (options.isDescribe && options.isDebug) || (options.isEmbedded && !options.isHeadless))
        return cue::Result<Options>::failure({cue::ErrorCategory::InvalidArgument, "Play.required_arguments"});
    return cue::Result<Options>::success(std::move(options));
}

/// @brief 終了時は短い期限で応答を排出する。切断済みなら追加の待機をしない
void drain(cue::PlayServer &a_server, std::uint32_t a_timeoutMilliseconds = 500)
{
    const auto deadline = GetTickCount64() + a_timeoutMilliseconds;
    while (a_server.has_pending_output() && GetTickCount64() < deadline)
    {
        auto polled = a_server.poll();
        if (!polled.has_value())
        {
            break;
        }
        if (a_server.has_pending_output())
        {
            Sleep(1);
        }
    }
}

/// @brief Game / World の通常失敗を親へ返す。Editor の Process に例外や終了を伝播しない
int fail(cue::PlayServer &a_server, const cue::Error &a_error)
{
    auto queued = a_server.send_error(a_error.operation + " (" + std::to_string(a_error.nativeCode) + ")");
    (void)queued;
    drain(a_server);
    return 1;
}

/// @brief 更新確定後の描画値と既知 Object の姿勢を複写し、Game / World の参照を Process 外へ渡さない
cue::Result<cue::PlayViewSnapshot> capture_view(cue::GameSession &a_session, const cue::Scene &a_scene)
{
    auto render = a_session.snapshot(true);
    if (!render.has_value())
    {
        return cue::Result<cue::PlayViewSnapshot>::failure(*render.try_error());
    }
    cue::PlayViewSnapshot view;
    view.tick = a_session.completed_ticks();
    view.render = render.take_value();
    // 追加 Scene の UUID は読込要求ごとに区別する。破棄済み Instance の値は転送しない
    const auto collect = [&](const cue::Scene &a_source, std::uint64_t a_ticket)
    {
        for (const auto &object : a_source.descriptor().objects)
        {
            if (!object.transform)
            {
                continue;
            }
            auto key = cue::make_scene_object_key(a_ticket, object.objectId);
            auto transform = a_session.read_transform(key);
            if (transform.has_value())
            {
                view.transforms.push_back({std::move(key), transform.take_value()});
            }
        }
    };
    view.hasStartupScene = a_session.has_startup_scene();
    if (view.hasStartupScene)
    {
        collect(a_scene, 0);
    }
    for (auto &instance : a_session.loaded_scenes())
    {
        collect(*instance.definition, instance.ticket);
        view.loadedScenes.push_back({instance.ticket, std::move(instance.definition)});
    }
    return cue::Result<cue::PlayViewSnapshot>::success(std::move(view));
}

/// @brief 親の開始許可と Debugger 接続を両方満たすまで、Game DLL を読まずに待つ
/// 待機中も IPC の Stop / 親切断を処理する。Scene は値で保持し、外部の World を作らない
cue::Result<std::optional<std::string>> wait_for_debugger(cue::PlayServer &a_server)
{
    using WaitResult = cue::Result<std::optional<std::string>>;
    auto announced = a_server.send_debug_waiting();
    if (!announced.has_value())
    {
        return WaitResult::failure(*announced.try_error());
    }
    const auto deadline = GetTickCount64() + 120000;
    std::optional<std::string> scene;
    while (GetTickCount64() < deadline || IsDebuggerPresent())
    {
        auto commands = a_server.poll();
        if (!commands.has_value())
        {
            return WaitResult::failure(*commands.try_error());
        }
        for (auto &command : *commands.try_value())
        {
            if (command.kind == cue::PlayCommand::Kind::Stop)
            {
                return WaitResult::success(std::nullopt);
            }
            if (command.kind == cue::PlayCommand::Kind::Start && !scene)
            {
                scene = std::move(command.sceneText);
            }
            else if (command.kind == cue::PlayCommand::Kind::ContinueDebug && scene && IsDebuggerPresent())
            {
                return WaitResult::success(std::move(scene));
            }
            else
            {
                return WaitResult::failure({cue::ErrorCategory::InvalidState, "Play.debug_command"});
            }
        }
        Sleep(1);
    }
    return WaitResult::failure({cue::ErrorCategory::InvalidState, "Play.debugger_timeout"});
}

/// @brief Snapshot と Game Module の所有を子 Process に閉じて実行する
int run(const Options &a_options, cue::PlayServer &a_server)
{
    // Metadata 子と Headless 子も含め、ゲーム DLL より先に Engine の利用権を確保する
    auto installationFiles = cue::create_windows_file_system();
    auto developmentRoot = cue::Path::create(CUE_REPOSITORY_ROOT);
    if (!installationFiles.has_value() || !developmentRoot.has_value())
        return fail(a_server,
                    !installationFiles.has_value() ? *installationFiles.try_error() : *developmentRoot.try_error());
    auto installation = cue::resolve_engine_installation(**installationFiles.try_value(), *developmentRoot.try_value());
    if (!installation.has_value())
    {
        return fail(a_server, *installation.try_error());
    }
    auto engineLease = cue::acquire_engine_use_lease(**installationFiles.try_value(), *installation.try_value());
    if (!engineLease.has_value())
    {
        return fail(a_server, *engineLease.try_error());
    }
    std::optional<std::string> debugScene;
    if (a_options.isDebug)
    {
        // LoadLibrary の静的初期化や Module 登録も接続後に置き、開始時の Breakpoint を取り逃さない
        auto waiting = wait_for_debugger(a_server);
        if (!waiting.has_value())
        {
            return fail(a_server, *waiting.try_error());
        }
        debugScene = waiting.take_value();
        if (!debugScene)
        {
            return 0;
        }
    }
    const bool reloadable = !a_options.isDebug && !a_options.isDescribe;
    auto module = cue::load_windows_game_module(a_options.module, a_options.moduleConfiguration, reloadable);
    if (!module.has_value())
    {
        return fail(a_server, *module.try_error());
    }
    auto described = a_server.send_types((*module.try_value())->types());
    if (!described.has_value())
    {
        return fail(a_server, *described.try_error());
    }
    if (a_options.isDescribe)
    {
        // 初回 Editor 起動の GPU 準備中も、大きい Metadata を途中で切断しない
        drain(a_server, 12000);
        return a_server.has_pending_output() ? 1 : 0;
    }
    // 未保存 Scene を親から受け取る。Game DLL を読み込むのはこの子 Process だけ
    std::optional<cue::Scene> scene;
    if (debugScene)
    {
        auto parsed = cue::Scene::parse(*debugScene);
        if (!parsed.has_value())
        {
            return fail(a_server, *parsed.try_error());
        }
        scene = parsed.take_value();
    }
    const auto deadline = GetTickCount64() + 15000;
    while (!scene && GetTickCount64() < deadline)
    {
        auto commands = a_server.poll();
        if (!commands.has_value())
        {
            return fail(a_server, *commands.try_error());
        }
        for (const auto &command : *commands.try_value())
        {
            if (command.kind == cue::PlayCommand::Kind::Stop)
            {
                return 0;
            }
            if (command.kind != cue::PlayCommand::Kind::Start)
            {
                return fail(a_server, {cue::ErrorCategory::InvalidArgument, "Play.expected_scene"});
            }
            auto parsed = cue::Scene::parse(command.sceneText);
            if (!parsed.has_value())
            {
                return fail(a_server, *parsed.try_error());
            }
            scene = parsed.take_value();
        }
        if (!scene)
        {
            Sleep(1);
        }
    }
    if (!scene)
    {
        return fail(a_server, {cue::ErrorCategory::InvalidState, "Play.scene_timeout"});
    }
    std::unique_ptr<cue::ThreadFactory> resourceThreads;
    std::unique_ptr<cue::Waiter> parseWaiter;
    std::unique_ptr<cue::JobSystem> parseJobs;
    std::unique_ptr<cue::ResourceManager> resources;
    cue::InputActionMap inputActions;
    if (a_options.contentRoot)
    {
        // 埋め込み表示は親が確定した階層を維持する。独立ウィンドウだけは起動時に自分で展開する
        if (!a_options.isEmbedded)
        {
            auto updated = cue::resolve_scene_prefabs(**installationFiles.try_value(), *a_options.contentRoot, *scene);
            if (!updated.has_value())
            {
                return fail(a_server, *updated.try_error());
            }
            if (*updated.try_value())
            {
                scene = updated.take_value();
            }
        }
        auto defaults = cue::load_game_input_actions(**installationFiles.try_value(), *a_options.contentRoot);
        if (!defaults.has_value())
        {
            return fail(a_server, *defaults.try_error());
        }
        inputActions = defaults.take_value();
        auto factory = cue::create_windows_thread_factory();
        if (!factory.has_value())
        {
            return fail(a_server, *factory.try_error());
        }
        resourceThreads = factory.take_value();
        auto waiter = cue::create_windows_waiter();
        if (!waiter.has_value())
        {
            return fail(a_server, *waiter.try_error());
        }
        parseWaiter = waiter.take_value();
        auto jobs = cue::JobSystem::create({.workerCount = 1}, *resourceThreads, *parseWaiter);
        if (!jobs.has_value() && jobs.try_error()->category == cue::ErrorCategory::PlatformFailure)
        {
            // Worker が起動できない場合も Scene の解析と公開順を維持する
            cue::report_log_error("Play.inline", *jobs.try_error(), cue::LogLevel::Warning);
            jobs = cue::JobSystem::create({.workerCount = 0}, *resourceThreads, *parseWaiter);
        }
        if (!jobs.has_value())
        {
            return fail(a_server, *jobs.try_error());
        }
        parseJobs = jobs.take_value();
        auto created = cue::create_project_streaming_manager(**installationFiles.try_value(), *a_options.contentRoot,
                                                            *resourceThreads);
        if (!created.has_value())
        {
            return fail(a_server, *created.try_error());
        }
        resources = created.take_value();
    }
    cue::ScriptDisplayState display{a_server.initial_display()};
    auto audio = cue::create_windows_session_audio(resources.get());
    auto parentHardware = a_server.initial_hardware();
    std::optional<bool> localTimer;
    // 描画は親 Editor の能力を使い、音声と I/O は Script を実行する子プロセスの状態を公開する
    const auto refreshHardware = [&](bool a_hasOutput)
    {
        using F = cue::HardwareFeature;
        auto next = parentHardware;
        const auto index = static_cast<std::size_t>(F::AudioOutput);
        next.features[index] = display.hardware.features[index];
        cue::HardwareManager hardware(next);
        hardware.update_audio(a_hasOutput);
        if (localTimer)
        {
            hardware.resolve(F::HighResolutionTimer, localTimer, true);
        }
        if (parseJobs)
        {
            hardware.resolve(F::JobWorkers, true, true, parseJobs->worker_count() ? cue::HardwareReason::None :
                                                                                cue::HardwareReason::InitializationFailed);
        }
        if (installationFiles.has_value())
        {
            hardware.resolve(F::AsyncFileRead, !(*installationFiles.try_value())->uses_synchronous_read_fallback(), true);
        }
        display.hardware = hardware.snapshot();
    };
    // 独立 Window では子の Device が決まってから Script の start を実行する
    std::unique_ptr<cue::GameSession> session;
    const auto startSession = [&]() -> cue::Result<void>
    {
        refreshHardware(audio && audio->has_output());
        cue::GameSaveConfig saves;
        if (!a_options.projectId.empty())
        {
            saves = {installationFiles.try_value()->get(), a_options.projectId, cue::SaveDomain::Play};
        }
        auto createdSession =
            cue::GameSession::create(*scene, module.take_value(),
                                     [&a_server](const cue::ScriptDiagnostic &a_diagnostic)
                                     {
                                         a_server.notify_log(a_diagnostic);
                                     }, resources.get(), {.jobs = parseJobs.get(), .hasPlayInspector = true}, std::move(inputActions),
                                     std::move(audio), &display, std::move(saves));
        if (!createdSession.has_value())
        {
            return cue::Result<void>::failure(*createdSession.try_error());
        }
        session = createdSession.take_value();
        return cue::Result<void>::success();
    };

    bool shouldStop = false;
    std::uint64_t ticks = 0;
    std::optional<std::uint64_t> pendingView;
    cue::GameInputState gameInput;
    // IPC は World の更新中に適用せず、Owner Thread 上の次の更新前で確定する
    const auto processCommands = [&]() -> cue::Result<void>
    {
        auto commands = a_server.poll();
        if (!commands.has_value())
        {
            return cue::Result<void>::failure(*commands.try_error());
        }
        for (const auto &command : *commands.try_value())
        {
            if (command.kind == cue::PlayCommand::Kind::Stop)
            {
                shouldStop = true;
                continue;
            }
            if (command.kind == cue::PlayCommand::Kind::RequestView)
            {
                if (!a_options.isEmbedded || pendingView)
                {
                    return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Play.view.request"});
                }
                pendingView = command.requestId;
                continue;
            }
            if (command.kind == cue::PlayCommand::Kind::Reload)
            {
                // 更新前の境界でのみ交換する。候補を破棄しても旧 Session の Tick は進められる
                auto candidate = cue::load_windows_game_module(a_options.module, a_options.moduleConfiguration, true);
                auto *next = candidate.has_value() ? candidate.try_value()->get() : nullptr;
                auto changed = next ? session->reload_scripts(candidate.take_value())
                                    : cue::Result<void>::failure(*candidate.try_error());
                auto sent = changed.has_value()
                                ? a_server.send_types(next->types(), command.requestId)
                                : a_server.reject_reload(command.requestId, changed.try_error()->operation);
                if (!sent.has_value())
                    return sent;
                continue;
            }
            if (command.kind == cue::PlayCommand::Kind::Hardware)
            {
                parentHardware = command.hardware;
                continue;
            }
            if (command.kind == cue::PlayCommand::Kind::Display)
            {
                // Editor からの変更は Script の変更通知として再送しない
                display.settings = command.display;
                continue;
            }
            if (command.kind == cue::PlayCommand::Kind::Input)
            {
                if (!a_options.isEmbedded)
                {
                    return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Play.input.embedded"});
                }
                // 同一 Tick の前に届いた押下 / 解放をまとめ、押されている状態だけは次 Tick へ残す
                gameInput.merge(command.input);
                continue;
            }
            if (command.kind == cue::PlayCommand::Kind::SetTransform)
            {
                auto changed = session->set_transform(command.objectId, command.transform);
                cue::PlayTransformAck ack;
                ack.requestId = command.requestId;
                ack.objectId = command.objectId;
                ack.transform = command.transform;
                ack.isAccepted = changed.has_value();
                if (!changed.has_value())
                {
                    ack.error = changed.try_error()->operation;
                }
                auto queued = a_server.send_transform_ack(ack);
                if (!queued.has_value())
                {
                    return queued;
                }
                continue;
            }
            if (command.kind != cue::PlayCommand::Kind::SetProperty)
            {
                return cue::Result<void>::failure({cue::ErrorCategory::InvalidArgument, "Play.unexpected_start"});
            }
            cue::PlayPropertyAck ack;
            ack.requestId = command.requestId;
            ack.objectId = command.objectId;
            ack.scriptInstanceId = command.scriptInstanceId;
            ack.value = command.value;
            auto applied = session->set_property(command.objectId, command.scriptInstanceId, command.value);
            ack.isAccepted = applied.has_value();
            if (!applied.has_value())
            {
                ack.error = applied.try_error()->operation;
            }
            auto queued = a_server.send_ack(ack);
            if (!queued.has_value())
            {
                return queued;
            }
            // Setter 内の異常で部分変更された Session を継続しない
            if (!applied.has_value() && !session->is_running())
            {
                return applied;
            }
        }
        return cue::Result<void>::success();
    };

    if (a_options.isHeadless)
    {
        // Window のない Editor Play でも FPS 制御は共通 FrameController に任せる
        // 単一 Owner 上で更新・IPC・抽出を直列化し、Debugger 停止後の大量追い付きは行わない
        auto createdServices = cue::create_windows_thread_services();
        if (!createdServices.has_value())
        {
            return fail(a_server, *createdServices.try_error());
        }
        auto services = createdServices.take_value();
        localTimer = services.hasHighResolutionTimer;
        const auto sessionStarted = startSession();
        if (!sessionStarted.has_value())
        {
            return fail(a_server, *sessionStarted.try_error());
        }
        auto frame = cue::game_frame_desc(a_options.isEmbedded ? cue::k_gameSimulationHz : 0u);
        cue::FrameController controller(frame, *services.clock, *services.waiter, *services.threadFactory);
        auto registered = controller.register_callbacks(
            [&](std::uint64_t, std::stop_token)
            {
                refreshHardware(session->has_audio_output());
                // ゲームからの表示変更は次の Tick から反映し、同じ Tick の入力座標系を保つ
                display.cameraAspect = cue::ScriptDisplayState::game_view_aspect(display.settings);
                auto updated = session->update(cue::k_gameSimulationStep, gameInput.take_frame());
                if (updated.has_value())
                {
                    ++ticks;
                }
                return updated;
            },
            [](std::uint64_t a_frame, std::stop_token)
            {
                // Embedded Play は子側の描画提出がないため、同じ Frame 境界でプロセスの使用量を記録する
                cue::trace_frame_activity(a_frame);
                return cue::Result<void>::success();
            });
        if (!registered.has_value())
        {
            return fail(a_server, *registered.try_error());
        }
        auto started = controller.start();
        if (!started.has_value())
        {
            return fail(a_server, *started.try_error());
        }
        auto ready = a_server.send_ready();
        if (!ready.has_value())
        {
            return fail(a_server, *ready.try_error());
        }
        while (!shouldStop && (!a_options.maxTicks || ticks < a_options.maxTicks))
        {
            auto commands = processCommands();
            if (!commands.has_value())
            {
                return fail(a_server, *commands.try_error());
            }
            if (shouldStop)
            {
                break;
            }
            auto stepped = controller.step();
            if (!stepped.has_value())
            {
                return fail(a_server, *stepped.try_error());
            }
            // 要求一件に対して更新確定後の最新値だけを返し、遅い Editor 向けの蓄積を作らない
            if (*stepped.try_value() && pendingView)
            {
                auto snapshot = capture_view(*session, *scene);
                if (!snapshot.has_value())
                {
                    return fail(a_server, *snapshot.try_error());
                }
                snapshot.try_value()->display = display.settings;
                snapshot.try_value()->displayRevision = display.revision;
                snapshot.try_value()->hasAudioOutput = session->has_audio_output();
                auto queued = a_server.send_view(*pendingView, *snapshot.try_value());
                if (!queued.has_value())
                {
                    return fail(a_server, *queued.try_error());
                }
                pendingView.reset();
            }
            if (!a_options.isEmbedded)
            {
                Sleep(1);
            }
        }
        auto stopped = controller.stop();
        if (!stopped.has_value())
        {
            return fail(a_server, *stopped.try_error());
        }
    }
    else
    {
        // 最初の実装は Main と Update を同じ Owner に固定する。Render は所有 Snapshot だけ読む
        std::unique_ptr<cue::ISceneRenderer> renderer;
        cue::SceneAssets assets;
        cue::RuntimeSceneTextures textures;
        cue::SceneRenderViews views;
        const auto setSkybox = [&](const cue::SceneSkyboxDescriptor &a_skybox,
                                   std::shared_ptr<const cue::TextureResource> a_texture)
        {
            views.skybox = std::move(a_texture);
            views.skyboxRotationRadians = a_skybox.rotationRadians;
            views.skyboxIntensity = a_skybox.intensity;
            if (a_skybox.isDiffuseIblEnabled)
            {
                auto coefficients = cue::project_diffuse_ibl(views.skybox->data);
                if (!coefficients.has_value())
                {
                    return cue::Result<void>::failure(*coefficients.try_error());
                }
                views.diffuseIbl = coefficients.take_value();
                views.diffuseIblIntensity = a_skybox.diffuseIblIntensity;
            }
            if (a_skybox.isSpecularIblEnabled)
            {
                auto filtered = cue::make_specular_ibl_preview(*views.skybox);
                if (!filtered.has_value())
                {
                    return cue::Result<void>::failure(*filtered.try_error());
                }
                views.skybox = filtered.take_value();
                views.hasPrefilteredSkybox = true;
                views.specularIblIntensity = a_skybox.specularIblIntensity;
            }
            return cue::Result<void>::success();
        };
        if (a_options.contentRoot)
        {
            auto &files = **installationFiles.try_value();
            auto catalog = cue::AssetCatalog::load(files, *a_options.contentRoot);
            if (!catalog.has_value())
            {
                return fail(a_server, *catalog.try_error());
            }
            auto loaded = cue::load_project_assets(files, *catalog.try_value());
            if (!loaded.has_value())
            {
                return fail(a_server, *loaded.try_error());
            }
            assets = loaded.take_value();
            if (const auto &skybox = scene->descriptor().skybox)
            {
                auto texture = cue::load_project_skybox(files, *catalog.try_value(), skybox->textureAssetId);
                if (!texture.has_value())
                {
                    return fail(a_server, *texture.try_error());
                }
                auto applied = setSkybox(*skybox, texture.take_value());
                if (!applied.has_value())
                {
                    return fail(a_server, *applied.try_error());
                }
            }
        }
        cue::WindowsHostConfig config;
        config.window = {"CueEngine Play", {display.settings.width, display.settings.height}};
        // 初回の GPU 検証や Shader 準備中も独立 Window のメッセージを処理する
        config.isStartupGraphPreparedInBackground = true;
        cue::configure_game_frames(config, display.settings.maxFps, cue::PhysicsSettings{}.maxWorkers);
        config.presentation.isVSyncEnabled = display.settings.isVSyncEnabled;
        config.presentation.isTearingAllowed = display.settings.isTearingAllowed;
        config.storage.mode =
            installation.try_value()->isPackaged ? cue::StorageMode::Product : cue::StorageMode::Development;
        config.storage.repositoryRoot = installation.try_value()->root;
        config.storage.applicationName = "CueEnginePlay-" + installation.try_value()->version;
        config.logging.isFileEnabled = false;
        config.callbacks.initializeRenderer = [&](cue::IBackend &a_backend, std::uint32_t, std::uint32_t)
        {
            auto created = cue::create_scene_renderer(a_backend);
            if (!created.has_value())
            {
                return cue::Result<void>::failure(*created.try_error());
            }
            renderer = created.take_value();
            return renderer->set_assets(assets.meshes, assets.materials);
        };
        std::atomic<float> cameraAspect{display.cameraAspect};
        config.graph.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle)
        {
            cameraAspect.store(static_cast<float>(a_graph.width()) / a_graph.height(), std::memory_order_relaxed);
            return renderer->add_passes(a_graph);
        };
        config.callbacks.simulationUpdate = [&](const cue::SimulationStep &a_step, std::stop_token)
        {
            if (shouldStop)
            {
                return cue::Result<void>::success();
            }
            ++ticks;
            display.cameraAspect = cameraAspect.load(std::memory_order_relaxed);
            return session->update(std::chrono::round<std::chrono::nanoseconds>(a_step.deltaTime));
        };
        // 同じ Cubemap でも Scene によって IBL の設定が異なるため設定と元 Texture を組にして再計算する
        cue::SceneSkyboxView lastStreamed;
        config.callbacks.prepareFrame = [&](const cue::FrameSimulationInfo &a_frame, std::stop_token)
        {
            auto snapshot = session->snapshot();
            if (!snapshot.has_value())
            {
                return cue::Result<void>::failure(*snapshot.try_error());
            }
            if (!session->has_startup_scene())
            {
                const auto *streamed = session->active_streamed_skybox();
                if (!streamed || !streamed->settings || !streamed->texture ||
                    streamed->texture != lastStreamed.texture || streamed->settings != lastStreamed.settings)
                {
                    views.skybox.reset();
                    views.diffuseIbl.reset();
                    views.hasPrefilteredSkybox = false;
                    views.specularIblIntensity = 0.0f;
                    lastStreamed = {};
                    if (streamed && streamed->settings && streamed->texture)
                    {
                        auto applied = setSkybox(*streamed->settings, streamed->texture);
                        if (!applied.has_value())
                        {
                            return applied;
                        }
                        lastStreamed = *streamed;
                    }
                }
            }
            const auto rejected = textures.budget_rejections();
            auto bound = textures.prepare_frame(*renderer, assets.materials, *snapshot.try_value(), parseJobs.get(),
                                                resources.get(),
                                                [&](std::string_view a_id) { return session->sprite(a_id); });
            if (!bound.has_value())
            {
                return cue::Result<void>::failure(*bound.try_error());
            }
            if (textures.budget_rejections() != rejected)
            {
                cue::report_log("Play", "GPU の Texture 予算を超えたため、既定の描画へ戻します", cue::LogLevel::Warning);
            }
            return renderer->publish_frame(a_frame.frameIndex, snapshot.take_value(), views);
        };
        config.callbacks.recordFrame =
            [&](std::uint64_t a_frame, std::stop_token a_stop, const cue::FrameCallback &a_record)
        { return renderer->render_frame(a_frame, [&]() { return a_record(a_frame, a_stop); }); };
        config.callbacks.reconfigureRenderer = [&](cue::IBackend &, std::uint32_t, std::uint32_t)
        { return renderer->discard_pending(); };
        config.callbacks.shutdownWindow = [&]()
        { return renderer ? renderer->shutdown() : cue::Result<void>::success(); };
        cue::WindowsHost host(std::move(config));
        auto started = host.initialize();
        if (!started.has_value())
        {
            return fail(a_server, *started.try_error());
        }
        parentHardware = cue::resolve_scene_hardware(host.hardware_snapshot(), {});
        const auto sessionStarted = startSession();
        if (!sessionStarted.has_value())
        {
            return fail(a_server, *sessionStarted.try_error());
        }
        auto ready = a_server.send_ready();
        if (!ready.has_value())
        {
            return fail(a_server, *ready.try_error());
        }
        // 独立した Play ウィンドウも製品と同じ Host の再構築経路を使う
        std::optional<std::uint64_t> appliedRevision;
        while (!shouldStop && (!a_options.maxTicks || ticks < a_options.maxTicks))
        {
            auto commands = processCommands();
            if (!commands.has_value())
            {
                return fail(a_server, *commands.try_error());
            }
            if (shouldStop)
            {
                break;
            }
            if (!host.has_pending_performance_settings())
            {
                if (appliedRevision == display.revision)
                {
                    display.settings = host.display_settings();
                }
                else
                {
                    appliedRevision = display.revision;
                    if (display.settings != host.display_settings())
                    {
                        auto requested = host.request_display_settings(display.settings);
                        if (!requested.has_value())
                        {
                            return fail(a_server, *requested.try_error());
                        }
                    }
                }
            }
            parentHardware = cue::resolve_scene_hardware(host.hardware_snapshot(), {});
            refreshHardware(session->has_audio_output());
            auto stepped = host.step();
            if (!stepped.has_value())
            {
                return fail(a_server, *stepped.try_error());
            }
            if (!*stepped.try_value())
            {
                break;
            }
        }
        auto stopped = host.shutdown();
        if (!stopped.has_value())
        {
            return fail(a_server, *stopped.try_error());
        }
    }
    auto stoppedWorld = session->shutdown();
    if (!stoppedWorld.has_value())
    {
        return fail(a_server, *stoppedWorld.try_error());
    }
    drain(a_server);
    return 0;
}
} // namespace

/// @brief 専用子 Process のみ Game Code を実行し、通常失敗を親へ返す
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    // Game Code の Native Crash で Modal を表示せず、親が終了 Code を監視する
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    std::unique_ptr<cue::PlayServer> server;
    try
    {
        auto options = read_options();
        if (!options.has_value())
        {
            return 2;
        }
        auto connected = cue::PlayServer::connect(options.try_value()->pipeName, options.try_value()->session,
                                                  options.try_value()->isDebug);
        if (!connected.has_value())
        {
            return 2;
        }
        server = connected.take_value();
        return run(*options.try_value(), *server);
    }
    catch (...)
    {
        return server ? fail(*server, {cue::ErrorCategory::Fatal, "Play.unexpected_exception"}) : 2;
    }
}

#include <GameHost/Windows/WindowsGame.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <Assets/AssetCatalog.h>
#include <Assets/AssetPack.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/ResourceManager.h>
#include <Assets/ShaderData.h>
#include <DX12/DX12Backend.h>
#include <DX12/DX12MeshPool.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12RenderDevice.h>
#include <Foundation/Windows/UtfConversion.h>
#include <GameRuntime/GameSession.h>
#include <GameRuntime/GameStartup.h>
#include <Memory/MemoryAllocator.h>
#include <Platform/Diagnostics.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Platform/Windows/WindowsGameInput.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <RHI/BackendFactory.h>
#include <Scene/Scene.h>
#include <SceneRender/SceneHardware.h>
#include <SceneRender/SceneRenderer.h>
#include <SceneRender/SceneResolution.h>
#include <ScriptRuntime/ScriptModule.h>
#include <WindowsHost/GameFramePolicy.h>
#include <WindowsHost/SceneAssets.h>
#include <WindowsHost/SessionAudio.h>
#include <WindowsHost/WindowsHost.h>

#include "AppValidation.h"
#include "RuntimeSceneTextures.h"

namespace cue
{
namespace
{
/// @brief 起動後も同じ Pack、Manager、Scene の所有参照を維持する。Pointer を捕捉するので本体は移動しない
struct ProductPack final
{
    std::unique_ptr<MemoryAllocator> allocator;
    std::unique_ptr<AssetPack> pack;
    JobSystem *cpuJobs = nullptr;
    std::unique_ptr<ResourceManager> resources;
    std::shared_ptr<const SceneResource> startupScene;
    ProductSceneAssets startupAssets;
    std::optional<SceneSkyboxDescriptor> startupSkybox;
};

/// @brief 起動 Scene と、同じ配布物から準備した描画資産を所有する
struct StartupContent final
{
    Scene scene;
    std::shared_ptr<const std::vector<CookedShader>> shaders;
    std::unique_ptr<ProductPack> source;
};

/// @brief ResourceManager で選んだ起動 Scene を読み、本文と索引の直接参照が一致した場合だけ公開する
Result<Scene> load_packed_scene(ProductPack &a_source, std::string_view a_id, std::stop_token a_stop)
{
    auto id = AssetId::parse(a_id, AssetKind::Scene);
    if (!id.has_value())
    {
        return Result<Scene>::failure(*id.try_error());
    }
    auto loaded = a_source.resources->load_scene(*id.try_value(), a_stop);
    if (!loaded.has_value())
    {
        return Result<Scene>::failure(*loaded.try_error());
    }
    auto entry = a_source.pack->lookup(*id.try_value());
    if (!entry.has_value())
    {
        return Result<Scene>::failure(*entry.try_error());
    }
    auto scene = Scene::parse_packed((*loaded.try_value())->bytes(), *id.try_value(), (*entry.try_value())->dependencies);
    if (scene.has_value())
    {
        a_source.startupScene = loaded.take_value();
    }
    return scene;
}

/// @brief Pack の索引と起動 Scene の依存だけを Worker で読み、完成した CPU 資源を Owner に渡す
Result<StartupContent> load_startup_content(IFileSystem &a_files, const Path &a_directory,
                                            const GameStartupConfig &a_startup, std::stop_token a_stop)
{
    using contentResult = Result<StartupContent>;
    std::optional<Scene> looseScene;
    if (a_startup.startupSceneAssetId.empty())
    {
        // 配布済み V1 App の Scene は従来の相対 Path から読む。描画依存は共通 Loader に渡す
        auto file = a_directory.join(a_startup.startupScene);
        if (!file.has_value())
        {
            return contentResult::failure(*file.try_error());
        }
        auto scene = Scene::load(a_files, *file.try_value());
        if (!scene.has_value())
        {
            return contentResult::failure(*scene.try_error());
        }
        looseScene.emplace(scene.take_value());
    }

    const bool needsPack = !looseScene || looseScene->descriptor().skybox.has_value() ||
        std::ranges::any_of(looseScene->descriptor().objects, [](const auto &a_object)
    {
        return a_object.material.has_value() || !a_object.materialSlotOverrides.empty() ||
               (a_object.effect && !a_object.effect->effectAssetId.empty()) ||
               (a_object.mesh && a_object.mesh->assetId != k_cubeMeshId);
    });
    auto source = std::make_unique<ProductPack>();
    auto allocator = MemoryAllocator::create();
    if (!allocator.has_value())
    {
        return contentResult::failure(*allocator.try_error());
    }
    source->allocator = allocator.take_value();
    auto pack = open_product_asset_pack(a_files, a_directory, needsPack, *source->allocator, a_stop);
    if (!pack.has_value())
    {
        return contentResult::failure(*pack.try_error());
    }
    source->pack = pack.take_value();
    auto resources = create_product_resource_manager(source->pack.get(), source->cpuJobs);
    if (!resources.has_value())
    {
        return contentResult::failure(*resources.try_error());
    }
    source->resources = resources.take_value();

    auto scene = looseScene ? Result<Scene>::success(std::move(*looseScene))
                            : load_packed_scene(*source, a_startup.startupSceneAssetId, a_stop);
    if (!scene.has_value())
    {
        return contentResult::failure(*scene.try_error());
    }
    auto assets = load_product_assets(*scene.try_value(), *source->resources, a_stop);
    if (!assets.has_value())
    {
        return contentResult::failure(*assets.try_error());
    }
    source->startupAssets = assets.take_value();
    source->startupSkybox = scene.try_value()->descriptor().skybox;

    std::shared_ptr<const std::vector<CookedShader>> shaders;
    if (source->pack && source->pack->uses_cooked_shaders())
    {
        // 固定描画経路が使用する Cook 済み Shader を Backend の生成前に用意する
        auto loaded = source->pack->read_shaders();
        if (!loaded.has_value())
        {
            return contentResult::failure(*loaded.try_error());
        }
        shaders = std::make_shared<const std::vector<CookedShader>>(loaded.take_value());
    }
    return contentResult::success({scene.take_value(), std::move(shaders), std::move(source)});
}

/// @brief 起動 Worker の回収後、同じ Manager を実行中の非同期要求に切り替える
Result<void> start_runtime_resources(ProductPack &a_source, JobSystem *a_cpuJobs, const GameStartupConfig &a_startup)
{
    auto factory = create_windows_thread_factory();
    if (!factory.has_value())
    {
        return Result<void>::failure(*factory.try_error());
    }
    a_source.cpuJobs = a_cpuJobs;
    return a_source.resources->start_async(**factory.try_value(),
        {.maxQueued = a_startup.streamingMaxQueued, .maxCachedBytes = a_startup.streamingCpuCacheBytes});
}

/// @brief 旧 Package に必要な Shader Compile 入力が配布先にあるか検証する
Result<void> validate_legacy_shader_files(IFileSystem &a_files, const Path &a_directory)
{
    constexpr std::array<const char *, 5> required{"dxcompiler.dll", "dxil.dll",
                                                   "EngineResources/Shader/Hlsl/StaticMesh.hlsl",
                                                   "EngineResources/Shader/Hlsl/IndirectStaticMesh.hlsl",
                                                   "EngineResources/Shader/Hlsl/FullscreenTriangle.hlsl"};
    for (const auto *name : required)
    {
        auto file = a_directory.join(name);
        if (!file.has_value())
        {
            return Result<void>::failure(*file.try_error());
        }
        auto info = a_files.stat(*file.try_value());
        if (!info.has_value())
        {
            return Result<void>::failure(*info.try_error());
        }
        if (!*info.try_value() || (**info.try_value()).type != FileType::Regular)
            return Result<void>::failure(
                {ErrorCategory::InvalidArgument, "GameApp.resource_missing:" + file.try_value()->utf8()});
    }
    return Result<void>::success();
}

/// @brief Cook 済み Shader を持たない旧配布物では、Backend 初期化前に従来の入力を確認する
Result<void> validate_startup_content(IFileSystem &a_files, const Path &a_directory, const StartupContent &a_content)
{
    return a_content.shaders ? Result<void>::success() : validate_legacy_shader_files(a_files, a_directory);
}

/// @brief 起動・実行失敗を共通診断へ送り、通常起動の失敗だけ Native Dialog で示す
void report_failure(const Error &a_error, bool a_showDialog) noexcept
{
    report_log_error("GameApp", a_error, LogLevel::Error);
    std::fprintf(stderr, "GameApp: %s (%lld)\n", a_error.operation.c_str(),
                 static_cast<long long>(a_error.nativeCode));
    if (a_showDialog)
    {
        try
        {
            auto text = utf8_to_utf16("Game could not run.\n" + a_error.operation);
            MessageBoxW(nullptr, text.has_value() ? text.try_value()->c_str() : L"Game could not run.",
                        L"CueEngine Game", MB_OK | MB_ICONERROR);
        }
        catch (...)
        {
            MessageBoxW(nullptr, L"Game could not run.", L"CueEngine Game", MB_OK | MB_ICONERROR);
        }
    }
}

/// @brief Script 診断は Host の配送先へ明示的に接続し、Runtime に Native 出力を持たせない
void report_script(std::uint32_t a_severity, std::string_view a_message)
{
    const auto level = a_severity == 0   ? LogLevel::Info
                       : a_severity == 1 ? LogLevel::Warning
                       : a_severity == 2 ? LogLevel::Error
                                         : LogLevel::Fatal;
    report_log("GameScript", std::string(a_message).c_str(), level);
}

/// @brief 検証済み Scene から開始 Snapshot を取得し、World の一意所有を Main へ渡す
Result<std::unique_ptr<GameSession>> start_session(const Scene &a_scene, CueScriptGetModuleFunction a_entry,
                                                   AppValidationMetrics &a_metrics, ResourceManager &a_resources,
                                                   InputActionMap a_inputActions,
                                                   SceneLoadingConfig a_loading = {}, ScriptDisplayState *a_display = nullptr)
{
    using sessionResult = Result<std::unique_ptr<GameSession>>;
    auto module = RuntimeGameModule::from_static(a_entry);
    if (!module.has_value())
    {
        return sessionResult::failure(*module.try_error());
    }
    a_metrics.isStaticRegistration = true;
    auto audio = create_windows_session_audio(&a_resources);
    if (a_display)
    {
        // start() からも出力の有無を判定できるようにしてから Session へ所有権を渡す
        HardwareManager hardware(a_display->hardware);
        hardware.update_audio(audio && audio->has_output());
        a_display->hardware = hardware.snapshot();
    }
    auto session = GameSession::create(a_scene, module.take_value(), report_script, &a_resources,
                                       std::move(a_loading), std::move(a_inputActions), std::move(audio), a_display);
    if (!session.has_value())
    {
        return session;
    }
    auto snapshot = (*session.try_value())->snapshot();
    if (!snapshot.has_value())
    {
        return sessionResult::failure(*snapshot.try_error());
    }
    observe_app_snapshot(a_metrics, *snapshot.try_value());
    return session;
}

/// @brief Platform Host の Frame 制御へ実行 Session と所有 Render Snapshot を接続する
Result<void> run_frames(IFileSystem &a_files, const Path &a_directory, const GameStartupConfig &a_startup,
                        CueScriptGetModuleFunction a_entry, const AppValidationOptions &a_options,
                        AppValidationMetrics &a_metrics, InputActionMap a_inputActions)
{
    std::optional<StartupContent> content;
    std::chrono::steady_clock::duration assetPreparationDuration{};
    // 読込 Worker を Host の JobSystem より先に止め、Pack と Allocator は最後まで維持する
    std::unique_ptr<ProductPack> runtimeSource;
    std::unique_ptr<ISceneRenderer> renderer;
    JobSystem *assetJobs = nullptr;
    std::vector<SceneMaterialDesc> activeMaterials;
    std::vector<SceneMaterialDesc> preparedMaterials;
    RuntimeSceneTextures textures;
    // 停止時に Session が未公開の Scene を取り消すため、Renderer と捕捉先を先に構築する
    // 製品では World と Window の Owner が同一。更新中は要求値だけを変更する
    ScriptDisplayState display{a_startup.display};
    std::uint64_t appliedRevision = 0;
    std::optional<DisplaySettings> previousDisplay;
    std::optional<std::chrono::steady_clock::time_point> confirmationDeadline;
    bool confirmDisplay = false;
    bool cancelDisplay = false;
    bool toggleFullscreen = false;
    bool applyingDisplay = false;
    std::unique_ptr<GameSession> session;
    WindowsGameInput input;
    dx12::DX12PipelineManager *pipelines = nullptr;
    dx12::DX12MeshPool *meshPool = nullptr;
    IRenderDevice *validationDevice = nullptr;
    AppValidationImage capture;
    std::optional<Error> captureFailure;
    WindowsHost *windowHost = nullptr;
    SceneResolution resolution;
    std::atomic<float> renderScale{a_startup.postProcess.renderScale};
    WindowsHostConfig config;
    config.window = {a_startup.windowTitle, {a_startup.windowWidth, a_startup.windowHeight}};
    // 初期の製品 Host は World Owner を Main と Update で共用し、Thread 移譲を行わない
    configure_game_frames(config, a_startup.targetFramesPerSecond, PhysicsSettings{}.maxWorkers);
    config.presentation.isVSyncEnabled = display.settings.isVSyncEnabled;
    config.presentation.isTearingAllowed = display.settings.isTearingAllowed;
    config.storage.mode = StorageMode::Product;
    config.storage.applicationName = a_startup.applicationName;
    config.isStartupGraphPreparedInBackground = !a_startup.startupSceneAssetId.empty();
    config.callbacks.initializeWindow = [&](Window &a_window)
    {
        input.set_captured(a_window.is_focused());
        auto registered = register_windows_message_handler(a_window, [&](const WindowsMessage &a_message)
        {
            if (a_message.message == WM_SETFOCUS)
            {
                input.set_captured(true);
            }
            if (a_message.message == WM_SYSKEYDOWN && a_message.wParam == VK_RETURN &&
                (a_message.lParam & (1LL << 29)) && !(a_message.lParam & (1LL << 30)))
            {
                toggleFullscreen = true;
                return WindowsMessageResult{true, 0};
            }
            if (confirmationDeadline && a_message.message == WM_KEYDOWN &&
                (a_message.wParam == VK_RETURN || a_message.wParam == VK_ESCAPE))
            {
                confirmDisplay = a_message.wParam == VK_RETURN;
                cancelDisplay = !confirmDisplay;
                return WindowsMessageResult{true, 0};
            }
            input.handle(a_message);
            return WindowsMessageResult{};
        });
        // Window が所有する Handler は Host の破棄で解放され、捕捉した入力状態はその後まで生存する
        return registered.has_value() ? Result<void>::success() : Result<void>::failure(*registered.try_error());
    };
    if (a_options.isRequested)
    {
        config.logging.isFileEnabled = false;
        config.logging.debugOutput = DebugLogOutput::Disabled;
    }
    config.callbacks.prepareStartupContent = [&](std::stop_token a_stop)
    {
        if (a_stop.stop_requested())
        {
            return Result<void>::success();
        }
        const auto started = std::chrono::steady_clock::now();
        auto loaded = load_startup_content(a_files, a_directory, a_startup, a_stop);
        if (!loaded.has_value())
        {
            const auto &error = *loaded.try_error();
            // Close を受けて中断した場合は、Window の通常終了として処理できるよう結果を公開しない
            if (a_stop.stop_requested() &&
                (error.operation == "AssetPack.cancelled" || error.operation == "ResourceManager.cancelled"))
                return Result<void>::success();
            return Result<void>::failure(error);
        }
        if (a_stop.stop_requested())
        {
            return Result<void>::success();
        }
        auto validated = validate_startup_content(a_files, a_directory, *loaded.try_value());
        if (!validated.has_value())
        {
            return validated;
        }
        assetPreparationDuration = std::chrono::steady_clock::now() - started;
        // Worker は CPU の所有値だけを書き、Main は Worker の回収後に読み取る
        if (!a_stop.stop_requested())
        {
            content.emplace(loaded.take_value());
        }
        return Result<void>::success();
    };
    config.callbacks.createBackend = [&, storageConfig = config.storage](IFileSystem *a_fileSystem, Clock &a_clock)
    {
        using backendResult = Result<std::unique_ptr<IBackend>>;
        if (!content)
        {
            return backendResult::failure({ErrorCategory::InvalidState, "GameApp.startup_content.unavailable"});
        }
        const auto &shaders = content->shaders;

        // 通常起動は製品ごとのユーザー領域を使う。自動検証は明示した一時 Directory 内だけに書く
        Path cacheDirectory;
        if (shaders && a_options.pipelineCacheDirectory)
        {
            cacheDirectory = *a_options.pipelineCacheDirectory;
        }
        else if (shaders && !a_options.isRequested)
        {
            auto storage = resolve_storage_paths(a_files, storageConfig);
            if (!storage.has_value())
            {
                return backendResult::failure(*storage.try_error());
            }
            cacheDirectory = std::move(storage.try_value()->psoCache);
        }
        // 製品は既定で実 GPU を要求し、検証で明示的に指定した場合だけ WARP を使う
        const auto selection = a_options.isWarp ? dx12::AdapterSelection::Warp : dx12::AdapterSelection::HardwareOnly;
        auto backend = dx12::DX12Backend::create(selection, {}, a_fileSystem, &a_clock, shaders, cacheDirectory);
        if (!backend.has_value())
        {
            return backendResult::failure(*backend.try_error());
        }
        auto created = backend.take_value();
        pipelines = &created->get_resource_context()->get_pipeline_manager();
        return backendResult::success(std::move(created));
    };
    config.callbacks.initializeRenderer = [&](IBackend &a_backend, std::uint32_t, std::uint32_t)
    {
        auto &assets = content->source->startupAssets;
        // 後から読み込む Scene でも固定 ID の Cube を利用できるように初期登録を維持する
        std::optional<MeshData> fallbackCube;
        if (!assets.builtinCube)
        {
            auto cube = create_cube_mesh();
            if (!cube.has_value())
            {
                return Result<void>::failure(*cube.try_error());
            }
            fallbackCube.emplace(cube.take_value());
        }
        const auto *cube = assets.builtinCube ? assets.builtinCube.get() : &*fallbackCube;
        SceneMemoryBudget budget;
        budget.textureBytes = a_startup.streamingGpuTextureBytes;
        if (a_startup.sceneResources.uploadMiB != 0)
        {
            budget.uploadBytes = a_startup.sceneResources.uploadMiB * 1024ull * 1024;
        }
        auto created = create_scene_renderer(a_backend, cube, budget);
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        renderer = created.take_value();
        auto published = renderer->set_assets(assets.render.meshes, assets.render.materials);
        if (a_options.report)
        {
            const auto usage = renderer->texture_usage();
            a_metrics.startupTextureTableSlots = usage.tableSlots;
            a_metrics.startupResidentTextureCount = usage.residentCount;
            a_metrics.startupResidentTextureBytes = usage.residentBytes;
            a_metrics.peakResidentTextureCount = usage.residentCount;
            a_metrics.peakResidentTextureBytes = usage.residentBytes;
            a_metrics.finalResidentTextureCount = usage.residentCount;
            meshPool = dynamic_cast<dx12::DX12MeshPool *>(a_backend.get_mesh_pool());
        }
        if (a_options.measuresGpu)
        {
            validationDevice = a_backend.get_render_device();
            if (!validationDevice)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "GameApp.validation_device"});
            }
            auto info = validationDevice->query_info();
            if (!info.has_value())
            {
                return Result<void>::failure(*info.try_error());
            }
            a_metrics.adapterName = std::move(info.try_value()->adapterName);
        }
        if (published.has_value())
        {
            // Texture 上書きは、現在公開中の Material の Base Color を参照する
            activeMaterials = std::move(assets.render.materials);
            assets.render.meshes = {};
            assets.builtinCube.reset();
        }
        return published;
    };
    config.graph.reuseBudgetBytes = a_startup.sceneResources.reuseMiB * 1024ull * 1024;
    config.graph.configure = [&](FrameGraph &a_graph, FrameGraphResourceHandle)
    {
        // 製品 App では照明方式が起動時に固定され、Deferred の場合だけ GBuffer を構築する
        auto added = renderer->add_passes(
            a_graph, {.enableDeferred = a_startup.lightingMode == SceneLightingMode::Deferred,
                      .enablePostProcessing = a_startup.postProcess != ScenePostProcess{},
                      .enableShadowAtlas = a_startup.sceneResources.enableShadowAtlas});
        return added.has_value() && a_options.image ? add_app_validation_capture(a_graph, capture) : std::move(added);
    };
    // 製品の Graph は Classic と VS を採用する。対応 GPU でも未収録の経路を利用可能と報告しない
    const auto refreshHardware = [&]()
    {
        HardwareManager hardware(windowHost->hardware_snapshot());
        hardware.resolve(HardwareFeature::AsyncFileRead, !a_files.uses_synchronous_read_fallback(), true);
        auto next = resolve_scene_hardware(hardware.snapshot(), {});
        // 出力喪失と初期化失敗を区別するため、Session 側の直前の状態を引き継ぐ
        if (session)
        {
            const auto index = static_cast<std::size_t>(HardwareFeature::AudioOutput);
            next.features[index] = display.hardware.features[index];
            HardwareManager output(next);
            output.update_audio(session->has_audio_output());
            next = output.snapshot();
        }
        display.hardware = next;
    };
    config.callbacks.main = [&](std::uint64_t, std::stop_token)
    {
        // Graph の計測は所有する Main で読み、Update には最新の倍率だけを公開する
        if (a_startup.postProcess.dynamicResolution)
        {
            auto performance = windowHost->graph_performance();
            if (!performance.has_value())
            {
                return Result<void>::failure(*performance.try_error());
            }
            renderScale.store(resolution.update(a_startup.postProcess, *performance.try_value()),
                              std::memory_order_relaxed);
        }
        if (session)
        {
            return Result<void>::success();
        }
        // I/O 成功後の最初の Frame で Owner Thread に World を構築する
        runtimeSource = std::move(content->source);
        if (runtimeSource->pack)
        {
            auto initializedJobs = windowHost->job_system();
            if (!initializedJobs.has_value())
            {
                return Result<void>::failure(*initializedJobs.try_error());
            }
            assetJobs = *initializedJobs.try_value();
        }
        auto started = start_runtime_resources(*runtimeSource, assetJobs, a_startup);
        if (!started.has_value())
        {
            return started;
        }
        SceneLoadingConfig loading;
        loading.jobs = assetJobs;
        if (runtimeSource->pack)
        {
            loading.parseScene = [&](const SceneResource &a_resource) -> Result<Scene>
            {
                auto id = AssetId::parse(a_resource.assetId, AssetKind::Scene);
                if (!id.has_value())
                {
                    return Result<Scene>::failure(*id.try_error());
                }
                auto entry = runtimeSource->pack->lookup(*id.try_value());
                if (!entry.has_value())
                {
                    return Result<Scene>::failure(*entry.try_error());
                }
                return Scene::parse_packed(a_resource.bytes(), *id.try_value(), (*entry.try_value())->dependencies);
            };
        }
        loading.startupEffects = std::move(runtimeSource->startupAssets.effects);
        loading.startupModels = std::move(runtimeSource->startupAssets.models);
        loading.startupMaterials = std::move(runtimeSource->startupAssets.materials);
        const auto renderAssets = [](std::span<const std::shared_ptr<const ModelResource>> a_models,
                                     std::span<const std::shared_ptr<const MaterialResource>> a_materials)
        {
            std::vector<SceneMeshDesc> meshes;
            std::vector<SceneMaterialDesc> materials;
            meshes.reserve(a_models.size());
            materials.reserve(a_materials.size());
            for (const auto &model : a_models)
            {
                if (model->asset.assetId != k_cubeMeshId)
                {
                    meshes.push_back(make_scene_mesh_desc(model->asset, model->mesh));
                }
            }
            for (const auto &material : a_materials)
            {
                materials.push_back(make_scene_material_desc(*material));
            }
            return std::pair{std::move(meshes), std::move(materials)};
        };
        loading.publishAssets = [&, renderAssets](auto a_models, auto a_materials, bool a_isUnloading)
        {
            auto [meshes, materials] = renderAssets(a_models, a_materials);
            auto published = textures.replace_scene_assets(*renderer, meshes, materials, a_isUnloading);
            if (published.has_value())
            {
                activeMaterials = std::move(materials);
            }
            return published;
        };
        loading.prepareAssets.begin = [&, renderAssets, assetJobs](auto a_models, auto a_materials)
        {
            auto [meshes, materials] = renderAssets(a_models, a_materials);
            auto started = textures.begin_scene_assets(*renderer, meshes, materials, assetJobs);
            if (started.has_value())
            {
                preparedMaterials = std::move(materials);
            }
            return started;
        };
        loading.prepareAssets.poll = [&]() { return textures.poll_scene_assets(*renderer); };
        loading.prepareAssets.commit = [&]()
        {
            auto committed = textures.commit_scene_assets(*renderer);
            if (committed.has_value())
            {
                activeMaterials = std::move(preparedMaterials);
            }
            return committed;
        };
        loading.prepareAssets.cancel = [&]()
        {
            textures.cancel_scene_assets(*renderer);
            preparedMaterials.clear();
        };
        refreshHardware();
        auto created = start_session(content->scene, a_entry, a_metrics, *runtimeSource->resources,
                                     std::move(a_inputActions), std::move(loading), &display);
        if (!created.has_value())
        {
            return Result<void>::failure(*created.try_error());
        }
        session = created.take_value();
        content.reset();
        return Result<void>::success();
    };
    config.callbacks.simulationUpdate = [&](const SimulationStep &a_step, std::stop_token)
    {
        // 製品 Host の Simulation は Window と同じ Owner Thread。0 更新の Frame では入力を保持する
        refreshHardware();
        // 確認中の Enter / Escape やポインターをゲームへ二重配送しない
        auto frame = input.take_frame();
        if (confirmationDeadline)
        {
            frame = {};
            frame.didReset = true;
        }
        return session->update(std::chrono::round<std::chrono::nanoseconds>(a_step.deltaTime), frame);
    };
    config.callbacks.prepareFrame = [&](const FrameSimulationInfo &a_frame, std::stop_token)
    {
        auto snapshot = session->snapshot(a_startup.postProcess.needs_motion());
        if (!snapshot.has_value())
        {
            return Result<void>::failure(*snapshot.try_error());
        }
        if (confirmationDeadline)
        {
            auto &widgets = snapshot.try_value()->gameUi;
            const auto seconds = std::chrono::ceil<std::chrono::seconds>(
                *confirmationDeadline - std::chrono::steady_clock::now()).count();
            widgets.insert(widgets.begin(), {GameUiKind::Button, {0.15f, 0.04f, 0.7f, 0.08f},
                               "表示設定を維持しますか？  Enter 決定 / Esc 戻す  " +
                                   std::to_string((std::max)(seconds, 0LL)) + " 秒"});
        }
        observe_app_snapshot(a_metrics, *snapshot.try_value());
        const auto rejected = textures.budget_rejections();
        auto bound = textures.prepare_frame(*renderer, activeMaterials, *snapshot.try_value(), assetJobs,
                                            runtimeSource->resources.get(), session.get());
        if (!bound.has_value())
        {
            return Result<void>::failure(*bound.try_error());
        }
        if (textures.budget_rejections() != rejected)
        {
            report_log("GameApp", "GPU の Texture 予算を超えたため、既定の描画へ戻します", LogLevel::Warning);
        }
        SceneRenderViews views;
        views.lightingMode = a_startup.lightingMode;
        views.useScreenEdgeLod = a_startup.useScreenEdgeLod;
        views.useBillboardLod = a_startup.useBillboardLod;
        views.isVignetteEnabled = a_startup.isVignetteEnabled;
        views.postProcess = a_startup.postProcess;
        views.dynamicScale = renderScale.load(std::memory_order_relaxed);
        views.animationTimeSeconds = snapshot.try_value()->animationTimeSeconds;
        if (const auto &skybox = runtimeSource->startupSkybox; skybox && session->has_startup_scene())
        {
            views.skybox = runtimeSource->startupAssets.skybox;
            views.skyboxRotationRadians = skybox->rotationRadians;
            views.skyboxIntensity = skybox->intensity;
            views.diffuseIbl = skybox->cookedDiffuseIbl;
            views.diffuseIblIntensity = skybox->diffuseIblIntensity;
            views.hasPrefilteredSkybox = skybox->hasCookedSpecularIbl;
            views.specularIblIntensity = skybox->isSpecularIblEnabled ? skybox->specularIblIntensity : 0.0f;
        }
        auto published = renderer->publish_frame(a_frame.frameIndex, snapshot.take_value(), std::move(views));
        if (published.has_value() && a_options.report)
        {
            if (*bound.try_value())
            {
                ++a_metrics.textureOverrideFrames;
            }
            const auto usage = renderer->texture_usage();
            a_metrics.peakResidentTextureCount = (std::max)(a_metrics.peakResidentTextureCount, usage.residentCount);
            a_metrics.peakResidentTextureBytes = (std::max)(a_metrics.peakResidentTextureBytes, usage.residentBytes);
            a_metrics.finalResidentTextureCount = usage.residentCount;
        }
        return published;
    };
    config.callbacks.recordFrame = [&](std::uint64_t a_frame, std::stop_token a_stop, const FrameCallback &a_record)
    {
        capture.shouldCopy = a_options.image && a_frame + 1 == a_options.maxFrames;
        return renderer->render_frame(a_frame, [&]() { return a_record(a_frame, a_stop); });
    };
    config.callbacks.reconfigureRenderer = [&](IBackend &, std::uint32_t, std::uint32_t)
    { return renderer->discard_pending(); };
    config.callbacks.shutdownWindow = [&]()
    {
        if (a_options.image)
        {
            // GPU の停止後、Backend の破棄前に撮影結果と Readback を回収する
            auto image = write_app_validation_image(a_files, *a_options.image, capture);
            if (!image.has_value())
            {
                captureFailure = *image.try_error();
            }
        }
        return renderer ? renderer->shutdown() : Result<void>::success();
    };
    const auto stopSession = [&]() -> Result<void>
    {
        if (!session)
        {
            return Result<void>::success();
        }
        auto active = std::move(session);
        a_metrics.completedSimulationTicks = active->completed_ticks();
        return active->shutdown();
    };
    config.callbacks.shutdownRuntimeWorkers = [&]
    {
        // Audio の I/O と Voice を回収してから、借用先の Asset Reader と実行ログを停止する
        auto stopped = stopSession();
        auto drained = runtimeSource ? runtimeSource->resources->shutdown() : Result<void>::success();
        if (!stopped.has_value() && !drained.has_value())
        {
            report_failure(*drained.try_error(), false);
        }
        return stopped.has_value() ? std::move(drained) : std::move(stopped);
    };
    WindowsHost host(std::move(config));
    windowHost = &host;
    const auto startupStarted = std::chrono::steady_clock::now();
    auto initialized = host.initialize();
    if (!initialized.has_value())
    {
        return initialized;
    }
    // 従来の Host 初期化計測には、起動前に行っていた Asset の読込時間を含めない
    a_metrics.hostInitializationNanoseconds =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - startupStarted -
                                                             assetPreparationDuration).count();
    if (pipelines)
    {
        // Frame 開始前の統計を採取し、Resize や後から生成した Pipeline を起動時間へ混ぜない
        const auto stats = pipelines->cache_stats();
        a_metrics.startupPsoMemoryHits = stats.pipelineHits;
        a_metrics.startupPsoCreations = stats.pipelineMisses;
        a_metrics.startupPsoDiskHits = stats.diskHits;
        a_metrics.startupPsoDiskMisses = stats.diskMisses;
        a_metrics.startupPsoDiskRejected = stats.diskRejected;
        a_metrics.startupPsoDiskLoadFailures = stats.diskLoadFailures;
        a_metrics.startupPsoDiskSaveFailures = stats.diskSaveFailures;
        a_metrics.startupPsoCreationNanoseconds = stats.creationNanoseconds;
    }
    // 排他への移行は Window の表示と初期化が完了した後に行う
    // start() がすでに変更を要求していても、復帰先にはプロジェクトの起動値を使う
    if (a_startup.display != host.display_settings())
    {
        auto queued = host.request_display_settings(a_startup.display);
        if (!queued.has_value())
        {
            auto stopped = host.shutdown();
            return stopped.has_value() ? std::move(queued) : std::move(stopped);
        }
        applyingDisplay = true;
    }
    std::optional<Error> failure;
    while (true)
    {
        auto stepped = host.step();
        if (!stepped.has_value())
        {
            failure = *stepped.try_error();
            break;
        }
        if (!*stepped.try_value())
        {
            break;
        }
        if (!host.has_pending_performance_settings())
        {
            if (applyingDisplay)
            {
                applyingDisplay = false;
                // 切り替え中の update() から新しい要求が届いていれば、実効値で上書きしない
                input.set_display(host.display_settings());
                if (previousDisplay)
                {
                    confirmationDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
                }
            }
            if (appliedRevision == display.revision && display.settings != host.display_settings())
            {
                display.settings = host.display_settings();
                input.set_display(display.settings);
            }
            if (confirmationDeadline && (confirmDisplay || cancelDisplay ||
                                         std::chrono::steady_clock::now() >= *confirmationDeadline))
            {
                if (!confirmDisplay && previousDisplay)
                {
                    display.settings = *previousDisplay;
                    ++display.revision;
                    applyingDisplay = true;
                }
                previousDisplay.reset();
                confirmationDeadline.reset();
                confirmDisplay = cancelDisplay = false;
            }
            if (toggleFullscreen)
            {
                auto &value = display.settings;
                value.mode = value.mode == DisplayMode::Windowed ? DisplayMode::Fullscreen : DisplayMode::Windowed;
                value.refreshHz = 0;
                value.isTearingAllowed = false;
                ++display.revision;
                toggleFullscreen = false;
            }
            if (appliedRevision != display.revision)
            {
                appliedRevision = display.revision;
                const auto old = host.display_settings();
                if (!applyingDisplay && !previousDisplay &&
                    (old.mode != display.settings.mode || old.width != display.settings.width ||
                     old.height != display.settings.height || old.monitor != display.settings.monitor ||
                     old.refreshHz != display.settings.refreshHz || old.aspectWidth != display.settings.aspectWidth ||
                     old.aspectHeight != display.settings.aspectHeight))
                {
                    previousDisplay = old;
                }
                auto queued = host.request_display_settings(display.settings);
                if (!queued.has_value())
                {
                    failure = *queued.try_error();
                    break;
                }
                applyingDisplay = true;
                confirmationDeadline.reset();
            }
        }
        auto progress = host.frame_progress();
        if (!progress.has_value())
        {
            failure = *progress.try_error();
            break;
        }
        a_metrics.completedRenders = progress.try_value()->renderedFrames;
        if (a_options.measuresGpu && a_metrics.completedRenders != 0)
        {
            auto sampled = sample_app_gpu(a_metrics, host, *validationDevice);
            if (!sampled.has_value())
            {
                failure = *sampled.try_error();
                break;
            }
        }
        if (a_options.maxFrames != 0 && a_metrics.completedRenders >= a_options.maxFrames)
        {
            break;
        }
    }
    // 停止処理でまとめて返す範囲を除き、実行中に回収した分だけを記録する
    if (meshPool)
    {
        a_metrics.reclaimedMeshRanges = meshPool->reclaimed_range_count();
    }
    // Frame を停止してから、Session、Audio、Asset Worker をこの順で回収する
    auto stopped = host.shutdown();
    if (!stopped.has_value())
    {
        if (failure)
        {
            report_failure(*stopped.try_error(), false);
        }
        else
        {
            failure = *stopped.try_error();
        }
    }
    auto shutdown = stopSession();
    if (!shutdown.has_value())
    {
        if (failure)
        {
            report_failure(*shutdown.try_error(), false);
        }
        else
        {
            failure = *shutdown.try_error();
        }
    }
    a_metrics.textureBudgetRejections = textures.budget_rejections();
    if (!failure && captureFailure)
    {
        failure = std::move(captureFailure);
    }
    a_metrics.hasNormalShutdown = !failure;
    return failure ? Result<void>::failure(*failure) : Result<void>::success();
}
} // namespace

int run_windows_game(CueScriptGetModuleFunction a_entry, const WindowsGameBuildIdentity &a_identity) noexcept
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    try
    {
        auto options = read_app_validation_options();
        if (!options.has_value())
        {
            report_failure(*options.try_error(), false);
            return 1;
        }
        auto files = create_windows_file_system();
        if (!files.has_value())
        {
            report_failure(*files.try_error(), !options.try_value()->isRequested);
            return 1;
        }
        AppValidationMetrics metrics;
        auto executed = [&]() -> Result<void>
        {
            auto directory = (*files.try_value())->executable_directory();
            if (!directory.has_value())
            {
                return Result<void>::failure(*directory.try_error());
            }
            auto startup = load_game_startup(**files.try_value(), *directory.try_value());
            if (!startup.has_value())
            {
                return Result<void>::failure(*startup.try_error());
            }
            if (startup.try_value()->platform != a_identity.platform ||
                startup.try_value()->architecture != a_identity.architecture ||
                startup.try_value()->configuration != a_identity.configuration)
                return Result<void>::failure({ErrorCategory::InvalidArgument, "GameApp.build_identity"});
            auto inputActions = load_game_input_actions(**files.try_value(), *directory.try_value());
            if (!inputActions.has_value())
            {
                return Result<void>::failure(*inputActions.try_error());
            }
            if (!options.try_value()->isValidateOnly)
                return run_frames(**files.try_value(), *directory.try_value(), *startup.try_value(), a_entry,
                                  *options.try_value(), metrics, inputActions.take_value());

            // 検証専用起動は Window を作らず、製品と同じ Pack の読込と Scene の解決を確認する
            auto content = load_startup_content(**files.try_value(), *directory.try_value(), *startup.try_value(), {});
            if (!content.has_value())
            {
                return Result<void>::failure(*content.try_error());
            }
            auto validated = validate_startup_content(**files.try_value(), *directory.try_value(), *content.try_value());
            if (!validated.has_value())
            {
                return validated;
            }
            auto &source = *content.try_value()->source;
            auto started = start_runtime_resources(source, nullptr, *startup.try_value());
            if (!started.has_value())
            {
                return started;
            }
            ScriptDisplayState display{startup.try_value()->display};
            auto session = start_session(content.try_value()->scene, a_entry, metrics, *source.resources,
                                         inputActions.take_value(), {}, &display);
            if (!session.has_value())
            {
                return Result<void>::failure(*session.try_error());
            }
            auto stopped = (*session.try_value())->shutdown();
            auto drained = source.resources->shutdown();
            metrics.hasNormalShutdown = stopped.has_value() && drained.has_value();
            if (!stopped.has_value() && !drained.has_value())
            {
                report_failure(*drained.try_error(), false);
            }
            return stopped.has_value() ? std::move(drained) : std::move(stopped);
        }();
        auto report = write_app_validation_report(**files.try_value(), *options.try_value(), metrics);
        if (!report.has_value())
        {
            report_failure(*report.try_error(), !options.try_value()->isRequested);
            if (executed.has_value())
            {
                return 1;
            }
        }
        if (!executed.has_value())
        {
            report_failure(*executed.try_error(), !options.try_value()->isRequested);
            return 1;
        }
        return 0;
    }
    catch (...)
    {
        report_failure({ErrorCategory::Fatal, "GameApp.unexpected_exception"}, false);
        return 2;
    }
}
} // namespace cue

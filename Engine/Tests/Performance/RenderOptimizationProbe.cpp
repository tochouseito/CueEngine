#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Editor/EditorApplication.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Foundation/Windows/Uuid.h>
#include <Math/Projection.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <Profiler/TracyProfiling.h>
#include <Project/Project.h>
#include <RHI/Backend.h>
#include <RHI/RenderDevice.h>
#include <SceneRender/SceneRenderer.h>
#include <WindowsHost/SceneAssets.h>
#include <WindowsHost/WindowsHost.h>

namespace
{
using namespace std::chrono_literals;
constexpr std::uint64_t k_warmupFrames = 90;
constexpr std::uint32_t k_routeFrames = 240;
constexpr cue::WindowSize k_probeSize{1280, 720};

/// @brief 既定の Render 設定を比較の基準とし、一度に指定された機能だけ変更する
[[nodiscard]] bool set_profile(std::string_view a_name, cue::SceneRenderViews &a_views)
{
    if (a_name == "off")
    {
        return true;
    }
    if (a_name == "cpu")
    {
        a_views.frustumCulling = cue::SceneFrustumCulling::Cpu;
    }
    else if (a_name == "section")
    {
        a_views.frustumCulling = cue::SceneFrustumCulling::CpuSection;
    }
    else if (a_name == "meshlet")
    {
        a_views.frustumCulling = cue::SceneFrustumCulling::CpuMeshlet;
    }
    else if (a_name == "delta")
    {
        a_views.useIncrementalUploads = true;
    }
    else if (a_name == "cpu-indirect")
    {
        a_views.indirectBuild = cue::SceneIndirectBuild::Cpu;
    }
    else if (a_name == "lod")
    {
        a_views.lod = true;
    }
    else if (a_name == "occlusion")
    {
        a_views.useOcclusionCulling = true;
    }
    else if (a_name == "clustered")
    {
        a_views.lightingMode = cue::SceneLightingMode::ClusteredForward;
    }
    else if (a_name == "switch")
    {
        a_views.isSecondaryVisible = true;
    }
    else
    {
        return false;
    }
    return true;
}

/// @brief 実行条件に使う整数を末尾まで読む
[[nodiscard]] bool read_count(std::string_view a_text, std::uint32_t &a_value)
{
    const auto *end = a_text.data() + a_text.size();
    const auto parsed = std::from_chars(a_text.data(), end, a_value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

/// @brief 失敗した操作を標準エラーへ残し、その実行を比較対象から除く
[[nodiscard]] int fail(const cue::Error &a_error)
{
    std::fprintf(stderr, "%s (%lld)\n", a_error.operation.c_str(), static_cast<long long>(a_error.nativeCode));
    return EXIT_FAILURE;
}

/// @brief Bistro の街角は毎回同じ経路をたどり、他の Scene は保存済み Camera から同じ角度で往復する
[[nodiscard]] cue::Result<cue::RenderCameraData> camera_at(
    const cue::RenderCameraData &a_camera, const cue::math::floatTransform &a_origin,
    std::uint64_t a_frame, bool a_isBistroExterior, bool a_isSecondary)
{
    const auto index = a_frame % k_routeFrames;
    const float progress = static_cast<float>(index) / static_cast<float>(k_routeFrames - 1);
    const float angle = 2.0f * cue::math::k_pi<float> * progress;
    auto pose = a_origin;
    if (a_isBistroExterior)
    {
        const float sweep = (1.0f - std::cos(angle)) * 0.5f;
        pose.position = {37.0f - 6.0f * sweep, 4.5f, 7.0f + 10.0f * sweep};
        const float yaw = 1.28f + 0.65f * std::sin(angle);
        const float pitch = -0.04f;
        pose.rotation = {std::sin(pitch * 0.5f) * std::cos(yaw * 0.5f),
                         std::cos(pitch * 0.5f) * std::sin(yaw * 0.5f),
                         -std::sin(pitch * 0.5f) * std::sin(yaw * 0.5f),
                         std::cos(pitch * 0.5f) * std::cos(yaw * 0.5f)};
    }
    else
    {
        const auto pan = cue::math::rotation_axis_angle(cue::math::float3{0.0f, 1.0f, 0.0f}, std::sin(angle) * 0.55f);
        if (!pan.has_value())
        {
            return cue::Result<cue::RenderCameraData>::failure(*pan.try_error());
        }
        pose.rotation = pose.rotation * *pan.try_value();
    }
    if (a_isSecondary)
    {
        pose.position.x += a_isBistroExterior ? 9.0f : 1.0f;
    }
    auto view = cue::math::view_from_transform(pose);
    if (!view.has_value())
    {
        return cue::Result<cue::RenderCameraData>::failure(*view.try_error());
    }
    return cue::Result<cue::RenderCameraData>::success(
        {view.take_value(), a_camera.verticalFovRadians, a_camera.nearClip, a_camera.farClip});
}

/// @brief 同じ Scene に等間隔の点光源を加えて Forward の負荷だけを比較する
void add_lights(cue::SceneRenderSnapshot &a_snapshot, const cue::math::float3 &a_origin, std::uint32_t a_count)
{
    a_snapshot.pointLights.reserve(a_snapshot.pointLights.size() + a_count);
    for (std::uint32_t i = 0; i < a_count; ++i)
    {
        const float x = static_cast<float>(i % 16u) - 7.5f;
        const float y = static_cast<float>((i / 16u) % 4u);
        const float z = -2.0f - static_cast<float>(i / 64u) * 3.0f;
        a_snapshot.pointLights.push_back({a_origin + cue::math::float3{x * 1.5f, y * 1.8f, z}, 3.5f,
                                          {1.0f, 0.85f, 0.65f}, 0.6f});
    }
}

/// @brief Trace の固定区間とカメラ位置を同じ論理 Frame 番号で再現する
int run(int a_count, wchar_t **a_args)
{
    if (a_count < 4 || a_count > 7)
    {
        std::fprintf(stderr, "CueRenderOptimizationProbe project.cueproj Scene.cuescene profile "
                             "[sample-frames] [extra-lights] [capture|capture-refresh]\n");
        return EXIT_FAILURE;
    }
    auto projectText = cue::utf16_to_utf8(a_args[1]);
    auto sceneText = cue::utf16_to_utf8(a_args[2]);
    auto profile = cue::utf16_to_utf8(a_args[3]);
    cue::SceneRenderViews requestedViews;
    if (!projectText.has_value() || !sceneText.has_value() || !profile.has_value() ||
        !set_profile(*profile.try_value(), requestedViews))
    {
        std::fprintf(stderr, "Invalid project, scene or profile\n");
        return EXIT_FAILURE;
    }
    const auto projectPath = cue::Path::create(*projectText.try_value());
    const auto sceneName = cue::Path::create(*sceneText.try_value());
    if (!projectPath.has_value() || !sceneName.has_value() || sceneName.try_value()->extension() != ".cuescene")
    {
        std::fprintf(stderr, "Invalid project or scene path\n");
        return EXIT_FAILURE;
    }
    std::uint32_t samples = k_routeFrames;
    std::uint32_t extraLights = 0;
    for (int index = 4; index < (std::min)(a_count, 6); ++index)
    {
        const auto text = cue::utf16_to_utf8(a_args[index]);
        if (!text.has_value() || !read_count(*text.try_value(), index == 4 ? samples : extraLights))
        {
            std::fprintf(stderr, "Invalid frame or light count\n");
            return EXIT_FAILURE;
        }
    }
    const auto captureMode = a_count == 7 ? std::wstring_view(a_args[6]) : std::wstring_view{};
    const bool refreshesSnapshot = captureMode == L"capture-refresh";
    if (samples == 0 || samples > 1800 || extraLights > cue::k_maxRenderPointLights ||
        (a_count == 7 && captureMode != L"capture" && !refreshesSnapshot))
    {
        std::fprintf(stderr, "Frame or light count outside the validation range\n");
        return EXIT_FAILURE;
    }

    auto fileSystem = cue::create_windows_file_system();
    if (!fileSystem.has_value())
    {
        return fail(*fileSystem.try_error());
    }
    auto &files = **fileSystem.try_value();
    auto project = cue::Project::load(files, *projectPath.try_value());
    if (!project.has_value())
    {
        return fail(*project.try_error());
    }
    auto scenePath = project.try_value()->content_directory().join(sceneName.try_value()->utf8());
    if (!scenePath.has_value())
    {
        return fail(*scenePath.try_error());
    }
    auto scene = cue::Scene::load(files, *scenePath.try_value());
    if (!scene.has_value())
    {
        return fail(*scene.try_error());
    }
    const auto &objects = scene.try_value()->descriptor().objects;
    const auto activeCamera = std::ranges::find_if(objects, [](const auto &a_object)
    { return a_object.isActive && a_object.camera.has_value(); });
    if (activeCamera == objects.end())
    {
        std::fprintf(stderr, "Scene requires an active camera\n");
        return EXIT_FAILURE;
    }
    const std::string cameraId = activeCamera->objectId;
    const bool isExterior = scenePath.try_value()->stem() == "BistroExterior";
    cue::EditorApplicationConfig editorConfig;
    editorConfig.generateId = cue::create_windows_uuid;
    editorConfig.contentRoot = project.try_value()->content_directory();
    editorConfig.sceneFile = *scenePath.try_value();
    auto editor = cue::EditorApplication::create(scene.take_value(), std::move(editorConfig));
    if (!editor.has_value())
    {
        return fail(*editor.try_error());
    }
    auto snapshot = (*editor.try_value())->preview_snapshot();
    auto origin = (*editor.try_value())->read_preview_world_pose(cameraId);
    if (!snapshot.has_value() || !origin.has_value())
    {
        return fail(!snapshot.has_value() ? *snapshot.try_error() : *origin.try_error());
    }
    if (!snapshot.try_value()->camera || snapshot.try_value()->pointLights.size() + extraLights > cue::k_maxRenderPointLights)
    {
        std::fprintf(stderr, "Unsupported camera or light workload\n");
        return EXIT_FAILURE;
    }
    if (extraLights)
    {
        add_lights(*snapshot.try_value(), isExterior ? cue::math::float3{33, 4, 14} : origin.try_value()->position,
                   extraLights);
    }
    auto catalog = cue::AssetCatalog::load(files, project.try_value()->content_directory());
    if (!catalog.has_value())
    {
        return fail(*catalog.try_error());
    }
    auto assets = cue::load_project_assets(files, *catalog.try_value(), nullptr, {},
        std::span<const cue::RenderObjectData>(snapshot.try_value()->objects));
    if (!assets.has_value())
    {
        return fail(*assets.try_error());
    }
    auto repository = cue::Path::create(CUE_REPOSITORY_ROOT);
    if (!repository.has_value())
    {
        return fail(*repository.try_error());
    }

    std::unique_ptr<cue::ISceneRenderer> renderer;
    std::vector<std::int64_t> snapshotTimes;
    snapshotTimes.reserve(refreshesSnapshot ? samples : 0);
    std::uint64_t published = 0;
    cue::WindowsHostConfig config;
    config.window = {"CueEngine Render Optimization", k_probeSize};
    config.frame = {2, false, 120};
    config.presentation.isWaitableEnabled = false;
    config.gpu = {2, 2};
    config.storage.repositoryRoot = repository.take_value();
    config.logging.isFileEnabled = false;
    config.jobWorkerCount = 0;
    config.callbacks.initializeRenderer = [&](cue::IBackend &a_backend, std::uint32_t, std::uint32_t)
    {
        auto *device = a_backend.get_render_device();
        const auto info = device->query_info();
        if (!info.has_value())
        {
            return cue::Result<void>::failure(*info.try_error());
        }
        std::fprintf(stdout, "adapter=%s software=%d\n", info.try_value()->adapterName.c_str(),
                     device->is_software_adapter() ? 1 : 0);
        // 計測 Scene の必要分だけを登録し、初回の転送は標本区間から外す
        auto created = cue::create_scene_renderer(a_backend, 768ull * 1024 * 1024);
        if (!created.has_value())
        {
            return cue::Result<void>::failure(*created.try_error());
        }
        renderer = created.take_value();
        return renderer->set_assets(assets.try_value()->meshes, assets.try_value()->materials);
    };
    config.callbacks.shutdownWindow = [&]
    {
        auto stopped = renderer ? renderer->shutdown() : cue::Result<void>::success();
        if (stopped.has_value())
        {
            renderer.reset();
        }
        return stopped;
    };
    config.graph.configure = [&](cue::FrameGraph &a_graph, cue::FrameGraphResourceHandle)
    {
        return renderer->add_passes(a_graph, {.hasSecondaryView = requestedViews.isSecondaryVisible});
    };
    config.callbacks.main = [&](std::uint64_t a_frame, std::stop_token)
    {
        auto views = requestedViews;
        auto frameResult = [&]() -> cue::Result<cue::SceneRenderSnapshot>
        {
            if (!refreshesSnapshot)
            {
                return cue::Result<cue::SceneRenderSnapshot>::success(*snapshot.try_value());
            }
            const auto begin = std::chrono::steady_clock::now();
            auto current = (*editor.try_value())->preview_snapshot();
            if (a_frame >= k_warmupFrames)
            {
                snapshotTimes.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - begin).count());
            }
            return current;
        }();
        if (!frameResult.has_value())
        {
            return cue::Result<void>::failure(*frameResult.try_error());
        }
        auto frame = frameResult.take_value();
        if (refreshesSnapshot && extraLights)
        {
            frame.pointLights = snapshot.try_value()->pointLights;
        }
        auto camera = camera_at(*frame.camera, *origin.try_value(), a_frame, isExterior, false);
        if (!camera.has_value())
        {
            return cue::Result<void>::failure(*camera.try_error());
        }
        views.primaryCamera = camera.take_value();
        if (views.isSecondaryVisible)
        {
            auto second = camera_at(*frame.camera, *origin.try_value(), a_frame, isExterior, true);
            if (!second.has_value())
            {
                return cue::Result<void>::failure(*second.try_error());
            }
            frame.camera = second.take_value();
            views.frustumCulling = static_cast<cue::SceneFrustumCulling>((a_frame / 60u) % 3u);
        }
        auto result = renderer->publish_frame(a_frame, std::move(frame), std::move(views));
        if (result.has_value())
        {
            published = a_frame + 1;
        }
        return result;
    };
    config.callbacks.recordFrame = [&](std::uint64_t a_frame, std::stop_token a_stop, const cue::FrameCallback &a_record)
    {
        return renderer->render_frame(a_frame, [&] { return a_record(a_frame, a_stop); });
    };
    cue::WindowsHost host(std::move(config));
    auto initialized = host.initialize();
    if (!initialized.has_value())
    {
        return fail(*initialized.try_error());
    }
    if (requestedViews.lod)
    {
        // LOD の一度だけ必要な生成・転送を、描画フレームの計測に含めない
        const auto deadline = std::chrono::steady_clock::now() + 45s;
        for (;;)
        {
            const auto ready = renderer->update_mesh_lods(true);
            if (!ready.has_value())
            {
                return fail(*ready.try_error());
            }
            if (*ready.try_value())
            {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                std::fprintf(stderr, "Mesh LOD preparation timed out\n");
                return EXIT_FAILURE;
            }
            std::this_thread::sleep_for(2ms);
        }
    }
    if (a_count == 7)
    {
        std::puts("READY");
        std::fflush(stdout);
        const auto deadline = std::chrono::steady_clock::now() + 20s;
        while (!cue::tracy_is_connected() && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(20ms);
        }
        if (!cue::tracy_is_connected())
        {
            std::fprintf(stderr, "TracyX connection timed out\n");
            return EXIT_FAILURE;
        }
    }

    const auto total = k_warmupFrames + samples;
    const auto deadline = std::chrono::steady_clock::now() + 90s;
    std::fprintf(stdout, "scene=%s profile=%s size=%ux%u warmup=%llu samples=%u lights=%zu\n",
                 sceneName.try_value()->utf8().c_str(), profile.try_value()->c_str(), k_probeSize.width, k_probeSize.height,
                 static_cast<unsigned long long>(k_warmupFrames), samples, snapshot.try_value()->pointLights.size());
    while (published < total && std::chrono::steady_clock::now() < deadline)
    {
        const auto step = host.step();
        if (!step.has_value())
        {
            return fail(*step.try_error());
        }
        if (!*step.try_value())
        {
            break;
        }
    }
    const auto stopped = host.shutdown();
    if (!stopped.has_value())
    {
        return fail(*stopped.try_error());
    }
    if (published != total)
    {
        std::fprintf(stderr, "Incomplete benchmark\n");
        return EXIT_FAILURE;
    }
    if (!snapshotTimes.empty())
    {
        std::ranges::sort(snapshotTimes);
        const auto median = snapshotTimes[(snapshotTimes.size() - 1) / 2] / 1000.0;
        const auto p95 = snapshotTimes[(snapshotTimes.size() - 1) * 95 / 100] / 1000.0;
        std::fprintf(stdout, "preview_snapshot_samples=%zu objects=%zu p50_us=%.3f p95_us=%.3f\n",
                     snapshotTimes.size(), snapshot.try_value()->objects.size(), median, p95);
    }
    return EXIT_SUCCESS;
}
} // namespace

/// @brief Windows の Unicode 引数で計測対象の Project と Scene を受け取る
int wmain(int a_count, wchar_t **a_args)
{
    try
    {
        return run(a_count, a_args);
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "%s\n", error.what());
        return EXIT_FAILURE;
    }
}

#include <EditorHost/EditorHost.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Assets/TextureData.h>
#include <DX12/DX12Backend.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12RenderDevice.h>
#include <Foundation/CpuMemory.h>
#include <WindowsHost/SceneAssets.h>

#include "../../Source/EditorHost/Private/PlayVisuals.h"
#include "../Support/RotateCubeCamera.h"
#include "../Support/TemporaryFiles.h"
#include "../Support/TestPhase.h"
#include "../Support/WarpShaderCache.h"

namespace
{
constexpr const char *k_decalId = "fd361ede-a074-4679-a442-18b522a20203";
constexpr const char *k_scriptId = "6c78eb99-aee8-4602-9fba-66fa96080f99";
constexpr const char *k_cubeId = "9a00d731-7759-424c-9ade-fd086d624551";

#define CUE_EMBEDDED_CHECK(...)                                                                                        \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Embedded Play failed at %d: %s\n", __LINE__, #__VA_ARGS__);                          \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief 未保存の Cube / Camera・照明・障害注入 Script を持つ Scene を作る
cue::Result<cue::Scene> make_scene(double a_mode)
{
    cue::SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Embedded Play Test";
    descriptor.ambientLight = cue::SceneAmbientLightDescriptor{{0.5f, 0.75f, 1.0f}, 0.3f};
    cue::SceneObjectDescriptor cube;
    cube.objectId = k_cubeId;
    cube.name = "Cube";
    cube.transform.emplace();
    cube.mesh.emplace();
    cue::ScriptDescriptor script;
    script.instanceId = k_scriptId;
    script.typeId = "test.Failure";
    script.properties.push_back({"mode", cue::ScriptPropertyKind::Number, a_mode, false});
    cube.scripts.push_back(std::move(script));
    descriptor.objects.push_back(std::move(cube));
    cue::tests::add_rotate_cube_camera(descriptor);
    auto &light = descriptor.objects.emplace_back();
    light.objectId = "b443d41d-3909-4895-b70e-82ae77e95df2";
    light.name = "Point Light";
    light.parentObjectId = descriptor.objects[1].objectId;
    light.transform->position = {1, 2, 3};
    // 正常 Play のケースだけ 6 面の影描画も有効にする
    light.pointLight = cue::ScenePointLightDescriptor{{1.0f, 0.5f, 0.25f}, 1.5f, 7.0f, a_mode == 6};
    light.spotLight = cue::SceneSpotLightDescriptor{{0.25f, 0.5f, 1.0f}, 1.25f, 8.0f, 10.0f, 25.0f, true};
    auto &sun = descriptor.objects.emplace_back();
    sun.objectId = "0910fe60-2188-4159-834d-06806381800a";
    sun.name = "Sun";
    sun.directionalLight = cue::SceneDirectionalLightDescriptor{{1.0f, 1.0f, 1.0f}, 1.0f, true};
    // 親の移動を含む投影箱と Material 参照を PlayHost から受け取る
    auto &decal = descriptor.objects.emplace_back();
    decal.objectId = "6af8dae3-099c-4faa-a094-40e2d758c9b2";
    decal.name = "Projector";
    decal.parentObjectId = descriptor.objects[1].objectId;
    decal.transform->position = {1, 2, 0};
    decal.material = cue::SceneMaterialDescriptor{k_decalId, true};
    return cue::Scene::create(std::move(descriptor));
}

/// @brief Editor の描画と Pipe を進め、子の停止・障害でも Editor step 自体が成功することを確認する
bool wait_editor(cue::EditorHost &a_host, const std::function<bool()> &a_ready,
                 std::chrono::seconds a_timeout = std::chrono::seconds(12))
{
    const auto deadline = std::chrono::steady_clock::now() + a_timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        auto stepped = a_host.step();
        if (!stepped.has_value() || !*stepped.try_value())
        {
            std::fprintf(stderr, "Editor step: %s\n",
                         stepped.has_value() ? "closed" : stepped.try_error()->operation.c_str());
            return false;
        }
        if (a_ready())
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto trace = a_host.play_stop_trace();
    const auto elapsed = [&](std::optional<std::uint64_t> a_time) -> long long
    { return a_time && trace.requested ? static_cast<long long>(*a_time - *trace.requested) : -1; };
    const auto cause = a_host.play_error();
    std::fprintf(stderr,
                 "Editor wait timeout, state %d error %.*s stop(ms) sent=%lld eof=%lld exit=%lld release=%lld\n",
                 int(a_host.play_state()), int(cause.size()), cause.empty() ? "" : cause.data(), elapsed(trace.sent),
                 elapsed(trace.pipeClosed), elapsed(trace.exited), elapsed(trace.released));
    return false;
}

/// @brief 一つの工程内で並行して進む準備も、同じ起点からの経過時間として記録する
void record_elapsed(const char *a_group, const char *a_event, std::chrono::steady_clock::time_point a_start)
{
    const auto elapsed = std::chrono::steady_clock::now() - a_start;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    std::fprintf(stderr, "CueTestPhase %s.%s %lld ms\n", a_group, a_event, static_cast<long long>(ms));
}

/// @brief Play ごとに別の子を起動し、実行姿勢と編集正本の分離、障害後の描画と再起動を検証する
int test_play_case(cue::EditorHost &a_host, double a_mode, const char *a_name)
{
    const cue::tests::TestPhase phase(a_name);
    std::fprintf(stderr, "Embedded Play mode %.0f\n", a_mode);
    CUE_EMBEDDED_CHECK(!a_host.play_view_snapshot());
    const auto start = std::chrono::steady_clock::now();
    CUE_EMBEDDED_CHECK(a_host.start_play().has_value());
    CUE_EMBEDDED_CHECK(wait_editor(a_host, [&] { return a_host.play_view_snapshot() != nullptr; }));
    record_elapsed(a_name, "FirstView", start);
    CUE_EMBEDDED_CHECK(a_host.play_state() == cue::PlayState::Running);
    CUE_EMBEDDED_CHECK(a_host.play_view_snapshot()->render.objects.size() == 1);
    CUE_EMBEDDED_CHECK(a_host.play_view_snapshot()->render.objectIds.size() == 1 &&
                       a_host.play_view_snapshot()->render.objectIds.front() == k_cubeId);
    const auto &lighting = a_host.play_view_snapshot()->render;
    CUE_EMBEDDED_CHECK(lighting.decals.size() == 1 && lighting.decals[0].materialId == k_decalId);
    const auto &box = lighting.decals[0].world.values;
    CUE_EMBEDDED_CHECK(box[3][0] == 1 && box[3][1] == 2 && box[3][2] == 3);
    CUE_EMBEDDED_CHECK(lighting.ambientLight && lighting.ambientLight->intensity == 0.3f &&
                       lighting.ambientLight->color == (cue::math::float3{0.5f, 0.75f, 1.0f}));
    CUE_EMBEDDED_CHECK(lighting.pointLights.size() == 1);
    const auto &light = lighting.pointLights.front();
    CUE_EMBEDDED_CHECK(light.position == (cue::math::float3{1, 2, 6}) && light.range == 7.0f &&
                       light.color == (cue::math::float3{1.0f, 0.5f, 0.25f}) && light.intensity == 1.5f &&
                       light.castsShadow == (a_mode == 6 ? 1u : 0u));
    // 子 Process の Snapshot を受け取っても、同じ平行光を Shadow Map の担当にする
    CUE_EMBEDDED_CHECK(lighting.directionalLights.size() == 1 && lighting.directionalLights.front().castsShadow == 1u);
    CUE_EMBEDDED_CHECK(lighting.spotLights.size() == 1);
    const auto &spot = lighting.spotLights.front();
    const auto angles = cue::spot_light_angle_cosines(10.0f, 25.0f);
    CUE_EMBEDDED_CHECK(angles && spot.position == light.position && spot.range == 8.0f &&
                       spot.color == (cue::math::float3{0.25f, 0.5f, 1.0f}) && spot.intensity == 1.25f &&
                       spot.direction == (cue::math::float3{0.0f, 0.0f, -1.0f}) &&
                       spot.cosInnerAngle == angles->inner && spot.cosOuterAngle == angles->outer &&
                       spot.castsShadow == 1u);

    if (a_mode == 6)
    {
        const auto initialTick = a_host.play_view_snapshot()->tick;
        const auto initialMatrix = a_host.play_view_snapshot()->render.objects[0].world;
        const auto sampleStart = std::chrono::steady_clock::now();
        CUE_EMBEDDED_CHECK(wait_editor(
            a_host,
            [&] { return a_host.play_view_snapshot() && a_host.play_view_snapshot()->tick >= initialTick + 8; }));
        const auto elapsed = std::chrono::steady_clock::now() - sampleStart;
        CUE_EMBEDDED_CHECK(elapsed >= std::chrono::milliseconds(70));
        CUE_EMBEDDED_CHECK(a_host.play_view_snapshot()->render.objects[0].world != initialMatrix);
        cue::math::floatTransform changed;
        changed.position.x = 2;
        CUE_EMBEDDED_CHECK(a_host.request_play_transform(k_cubeId, changed).has_value());
        CUE_EMBEDDED_CHECK(wait_editor(a_host,
                                       [&]
                                       {
                                           return a_host.play_view_snapshot() &&
                                                  a_host.play_view_snapshot()->render.objects[0].world.values[3][0] ==
                                                      2;
                                       }));
        auto transform = a_host.read_preview_transform(k_cubeId);
        CUE_EMBEDDED_CHECK(transform.has_value() && transform.try_value()->position.x == 0);
        CUE_EMBEDDED_CHECK(a_host.stop_play().has_value());
        CUE_EMBEDDED_CHECK(!a_host.play_view_snapshot());
        CUE_EMBEDDED_CHECK(wait_editor(a_host, [&] { return a_host.play_state() == cue::PlayState::Stopped; }));
        CUE_EMBEDDED_CHECK(a_host.start_play().has_value());
        CUE_EMBEDDED_CHECK(wait_editor(a_host, [&] { return a_host.play_view_snapshot() != nullptr; }));
        CUE_EMBEDDED_CHECK(a_host.play_view_snapshot()->render.objects[0].world.values[3][0] == 0);
        CUE_EMBEDDED_CHECK(a_host.stop_play().has_value());
        CUE_EMBEDDED_CHECK(wait_editor(a_host, [&] { return a_host.play_state() == cue::PlayState::Stopped; }));
    }
    else
    {
        // PlayFailureGame は 20 Tick を超えてから障害を起こす。負荷が高い場合も Stop が先行しないようにする
        constexpr auto k_readyTick = 20;
        const auto isReady = [&]
        {
            const auto *view = a_host.play_view_snapshot();
            return view && view->tick >= k_readyTick;
        };
        CUE_EMBEDDED_CHECK(wait_editor(a_host, isReady));
        // Inspector と同じ経路で子だけに障害を指定し、編集正本は通常状態に保つ
        const auto recovery = std::chrono::steady_clock::now();
        CUE_EMBEDDED_CHECK(
            a_host.request_play_property(k_cubeId, k_scriptId, {"mode", cue::ScriptPropertyKind::Number, a_mode})
                .has_value());
        if (a_mode == 5)
        {
            // 子の Update が停止するまで Editor 自身は描画と操作を継続する
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            CUE_EMBEDDED_CHECK(wait_editor(a_host, [&] { return std::chrono::steady_clock::now() >= deadline; }));
            CUE_EMBEDDED_CHECK(a_host.stop_play().has_value());
        }
        const auto terminal = a_mode == 7 ? cue::PlayState::Stopped : cue::PlayState::Failed;
        CUE_EMBEDDED_CHECK(wait_editor(a_host, [&] { return a_host.play_state() == terminal; }));
        CUE_EMBEDDED_CHECK(!a_host.play_view_snapshot());
        if (a_mode == 5)
        {
            CUE_EMBEDDED_CHECK(a_host.play_error() == "Play.stop_timeout");
        }
        if (a_mode == 4)
        {
            CUE_EMBEDDED_CHECK(a_host.play_error().starts_with("Play process exited: "));
        }
        const auto before = a_host.frame_progress();
        CUE_EMBEDDED_CHECK(before.has_value());
        CUE_EMBEDDED_CHECK(wait_editor(a_host,
                                       [&]
                                       {
                                           auto progress = a_host.frame_progress();
                                           return progress.has_value() && progress.try_value()->renderedFrames >
                                                                              before.try_value()->renderedFrames + 2;
                                       }));
        record_elapsed(a_name, "Recovery", recovery);
        if (a_mode == 4)
        {
            // Native Crash 後も同じ Editor が新しい子を開始でき、停止時に View を回収する
            CUE_EMBEDDED_CHECK(a_host.start_play().has_value());
            // 障害が発動する時点を越えても前の子の設定を引き継がない
            CUE_EMBEDDED_CHECK(wait_editor(a_host,
                                           [&]
                                           {
                                               const auto *view = a_host.play_view_snapshot();
                                               return view && view->tick > k_readyTick;
                                           }));
            CUE_EMBEDDED_CHECK(a_host.stop_play().has_value());
            CUE_EMBEDDED_CHECK(wait_editor(a_host, [&] { return a_host.play_state() == cue::PlayState::Stopped; }));
            CUE_EMBEDDED_CHECK(!a_host.play_view_snapshot());
        }
    }
    return 0;
}

/// @brief 正常系と障害系で異なる表示設定を維持し、同じ設定の障害系だけ描画資源を再利用する
int test_editor(const cue::Path &a_executable, const cue::Path &a_module, bool a_isLiveEdit, bool a_useHardware)
{
    auto scene = make_scene(a_isLiveEdit ? 6 : 0);
    CUE_EMBEDDED_CHECK(scene.has_value());
    auto original = scene.try_value()->serialize();
    CUE_EMBEDDED_CHECK(original.has_value());
    cue::EditorHostConfig config;
    config.window = {"CueEngine Embedded Play Test", {640, 480}};
    config.frame = {1, false, 60};
    config.initialScene = scene.take_value();
    config.playExecutable = a_executable;
    config.scriptModule = a_module;
    config.gameConfiguration = cue::current_game_build_configuration();
    config.imgui.settingsFile.clear();
    // 正常な Play では二つの画像を並べ、同じ UI 記録で両方の SRV を参照する
    config.imgui.isDockingEnabled = !a_isLiveEdit;
    config.logging.isFileEnabled = false;
    config.buildUi = [] { return cue::Result<void>::success(); };
    const auto adapter =
        a_useHardware ? cue::dx12::AdapterSelection::HardwarePreferred : cue::dx12::AdapterSelection::Warp;
    auto directory = cue::tests::warp_shader_cache_directory(adapter);
    CUE_EMBEDDED_CHECK(directory.has_value());
    if (!directory.try_value()->is_empty())
    {
        config.storage.shaderCacheOverride = directory.take_value();
    }
    bool isHardware = false;
    // 統計を読む間だけ Backend の所有する Manager を借り、Host の停止前に参照を破棄する
    const cue::dx12::DX12PipelineManager *pipelines = nullptr;
    config.createBackend = [adapter, &isHardware, &pipelines](cue::IFileSystem *a_files, cue::Clock &a_clock)
    {
        auto backend = cue::dx12::DX12Backend::create(adapter, {}, a_files, &a_clock);
        if (!backend.has_value())
        {
            return cue::Result<std::unique_ptr<cue::IBackend>>::failure(*backend.try_error());
        }
        const auto *resources = (*backend.try_value())->get_resource_context();
        if (!resources)
        {
            return cue::Result<std::unique_ptr<cue::IBackend>>::failure(
                {cue::ErrorCategory::InvalidState, "EmbeddedPlay.no_resource_context"});
        }
        pipelines = &resources->get_pipeline_manager();
        isHardware = !(*backend.try_value())->get_render_device()->is_software_adapter();
        return cue::Result<std::unique_ptr<cue::IBackend>>::success(backend.take_value());
    };
    const char *group = a_isLiveEdit ? "LiveEditor" : "RecoveryEditor";
    cue::EditorHost host(std::move(config));
    {
        const cue::tests::TestPhase phase(a_isLiveEdit ? "LiveEditor.Initialize" : "RecoveryEditor.Initialize");
        CUE_EMBEDDED_CHECK(host.initialize().has_value());
    }
    CUE_EMBEDDED_CHECK(isHardware == a_useHardware && pipelines);

    // 初回の CPU Render 完了と Describe の終了は別の step で観測されることがある
    const auto start = std::chrono::steady_clock::now();
    bool hasRendered = false;
    bool hasDescribed = false;
    const auto ready = [&]
    {
        if (host.play_state() == cue::PlayState::Failed)
        {
            return true;
        }
        if (!hasRendered)
        {
            const auto progress = host.frame_progress();
            if (!progress.has_value())
            {
                return true;
            }
            if (progress.try_value()->renderedFrames > 0)
            {
                record_elapsed(group, "FirstRender", start);
                hasRendered = true;
            }
        }
        if (!hasDescribed && host.play_state() == cue::PlayState::Stopped)
        {
            record_elapsed(group, "Describe", start);
            hasDescribed = true;
        }
        return hasRendered && hasDescribed;
    };
    CUE_EMBEDDED_CHECK(wait_editor(host, ready, std::chrono::seconds(90)));
    CUE_EMBEDDED_CHECK(hasRendered && hasDescribed && host.play_state() == cue::PlayState::Stopped);

    // 障害を起こす値は子にだけ送り、次の Play が直前の設定や View を引き継がないことを確認する
    struct PlayCase
    {
        double mode;
        const char *name;
    };
    constexpr PlayCase k_cases[] = {{6, "LiveEdit"}, {4, "CrashRecovery"}, {5, "HangRecovery"}, {7, "ChildStop"}};
    for (const auto &[mode, name] : k_cases)
    {
        if ((mode == 6) != a_isLiveEdit)
        {
            continue;
        }
        if (const auto failed = test_play_case(host, mode, name))
        {
            return failed;
        }
        CUE_EMBEDDED_CHECK(!host.play_view_snapshot());
        CUE_EMBEDDED_CHECK(
            !host.request_play_property(k_cubeId, k_scriptId, {"mode", cue::ScriptPropertyKind::Number, mode})
                 .has_value());
        const auto after = host.scene()->serialize();
        CUE_EMBEDDED_CHECK(after.has_value() && *after.try_value() == *original.try_value());
    }
    const auto stats = pipelines->cache_stats();
    pipelines = nullptr;
    std::fprintf(stderr, "%s DXIL hits=%llu compiles=%llu PSO misses=%llu\n", group, stats.shaderDiskHits,
                 stats.shaderCompilations, stats.pipelineMisses);
    std::fprintf(stderr, "CueTestPhase %s.DXC %llu ms\n", group, stats.shaderCompileNanoseconds / 1000000ULL);
    const cue::tests::TestPhase shutdown(a_isLiveEdit ? "LiveEditor.Shutdown" : "RecoveryEditor.Shutdown");
    CUE_EMBEDDED_CHECK(host.shutdown().has_value());
    return 0;
}

/// @brief 登録済みの Model と Slot のみ残し、別 Object へ移植せず最新の位置で描画する
bool keeps_previous_play_visual()
{
    cue::SceneDescriptor play;
    auto &object = play.objects.emplace_back();
    object.objectId = k_cubeId;
    object.mesh.emplace();
    cue::SceneRenderSnapshot snapshot;
    snapshot.objectIds.emplace_back(k_cubeId);
    auto &visual = snapshot.objects.emplace_back();
    visual.meshId = "ready";
    visual.materialSlotOverrides.push_back({"slot", "old"});
    const std::unordered_map<std::string, std::size_t> indices{{k_cubeId, 0}};
    const auto registered = [](const cue::RenderObjectData &a_data)
    {
        return a_data.meshId == "ready" && a_data.materialSlotOverrides.size() == 1 &&
               a_data.materialSlotOverrides.front().materialAssetId == "old";
    };
    cue::resolve_play_visuals(play, indices, snapshot, registered);
    visual.world.values[3][0] = 5.0f;
    visual.meshId = "failed";
    visual.materialSlotOverrides.front().materialAssetId = "missing";
    cue::resolve_play_visuals(play, indices, snapshot, registered);
    if (!registered(visual) || visual.world.values[3][0] != 5.0f)
    {
        return false;
    }
    snapshot.objectIds[0] = "other";
    visual.meshId = "different";
    cue::resolve_play_visuals(play, indices, snapshot, registered);
    return visual.meshId == "different";
}

/// @brief 実際のアセットを子で評価し、追加した GPU 用の値が Editor に到着するまで確認する
int test_effect_play(const cue::Path &a_executable, const cue::Path &a_module, const cue::Path &a_root)
{
    cue::SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Arc Beam";
    auto &object = descriptor.objects.emplace_back();
    object.objectId = k_cubeId;
    object.name = "Beam";
    object.effect = cue::SceneEffectDescriptor{"b5fc83f1-7415-40d0-82bc-20a53daa4b24", true};
    auto &spark = descriptor.objects.emplace_back();
    spark.objectId = "c555ea21-e18b-4bd3-9cc3-b8768ac3d776";
    spark.name = "SparkArc";
    spark.effect = cue::SceneEffectDescriptor{"178765ad-ae17-4438-945b-1bf0dcd2cf6f", true};
    auto scene = cue::Scene::create(std::move(descriptor));
    auto created = cue::PlayClient::create({a_executable, a_module, true, 0, true, {}, a_root});
    CUE_EMBEDDED_CHECK(scene.has_value() && created.has_value());
    auto client = created.take_value();
    CUE_EMBEDDED_CHECK(client->start(*scene.try_value()).has_value());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (!client->view_snapshot() && std::chrono::steady_clock::now() < deadline)
    {
        CUE_EMBEDDED_CHECK(client->poll().has_value() && client->state() != cue::PlayState::Failed);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto *snapshot = client->view_snapshot();
    CUE_EMBEDDED_CHECK(snapshot && snapshot->render.effectEmitters.size() == 14 &&
                       snapshot->render.pointLights.size() == 4);
    const auto &core = snapshot->render.effectEmitters[1];
    CUE_EMBEDDED_CHECK(core.renderMode == cue::EffectRenderMode::Beam && core.particles.beamLength == 4.0f &&
                       core.particles.emissive == 2.0f && core.direction.x > 0.99f &&
                       core.particleGradient[3][3] == 1 && core.particleSizeCurve.back() == 1);
    // 旧形式と新形式を同時に再生し、子の参照が別作品の同じノード番号に向かないことも確認する
    const auto &items = snapshot->render.effectEmitters;
    const auto &trail = items[11];
    const auto &child = items[12];
    CUE_EMBEDDED_CHECK(items[5].advanced.segments == 24 && trail.advanced.depthCollision &&
                       trail.instanceKey != 0 && trail.preserveHistory &&
                       child.advanced.trigger == cue::EffectTrigger::Collision &&
                       child.eventSourceKey == trail.instanceKey && child.lifetimeTable.size() == cue::k_effectLutSize);
    CUE_EMBEDDED_CHECK(client->stop().has_value());
    while (client->state() != cue::PlayState::Stopped && std::chrono::steady_clock::now() < deadline)
    {
        CUE_EMBEDDED_CHECK(client->poll().has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CUE_EMBEDDED_CHECK(client->state() == cue::PlayState::Stopped);
    return 0;
}

/// @brief GPU の初期化から独立して、実 PlayHost が投影箱と参照を返すことを検証する
int test_decal_play(const cue::Path &a_executable, const cue::Path &a_module)
{
    auto scene = make_scene(6);
    auto created = cue::PlayClient::create({a_executable, a_module, true, 0, true});
    CUE_EMBEDDED_CHECK(scene.has_value() && created.has_value());
    auto client = created.take_value();
    const cue::DisplaySettings initial{1600, 900, 120, cue::DisplayMode::Borderless, 0, 0, 4, 3};
    CUE_EMBEDDED_CHECK(client->start(*scene.try_value(), initial).has_value());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (!client->view_snapshot() && std::chrono::steady_clock::now() < deadline)
    {
        CUE_EMBEDDED_CHECK(client->poll().has_value() && client->state() != cue::PlayState::Failed);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto *snapshot = client->view_snapshot();
    CUE_EMBEDDED_CHECK(snapshot && snapshot->render.decals.size() == 1);
    const auto &decal = snapshot->render.decals.front();
    CUE_EMBEDDED_CHECK(decal.materialId == k_decalId);
    const auto &offset = decal.world.values[3];
    CUE_EMBEDDED_CHECK(offset[0] == 1 && offset[1] == 2 && offset[2] == 3);
    // 同じ Play セッションを維持し、描画データと共に初期値と変更後の表示条件が往復する
    CUE_EMBEDDED_CHECK(snapshot->display == initial);
    const cue::DisplaySettings changed{1920, 1080, 0, cue::DisplayMode::Windowed};
    CUE_EMBEDDED_CHECK(client->submit_display(changed).has_value());
    while (client->view_snapshot() && client->view_snapshot()->display != changed &&
           std::chrono::steady_clock::now() < deadline)
    {
        CUE_EMBEDDED_CHECK(client->poll().has_value() && client->state() == cue::PlayState::Running);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CUE_EMBEDDED_CHECK(client->view_snapshot() && client->view_snapshot()->display == changed);
    CUE_EMBEDDED_CHECK(client->stop().has_value());
    while (client->state() != cue::PlayState::Stopped && std::chrono::steady_clock::now() < deadline)
    {
        CUE_EMBEDDED_CHECK(client->poll().has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CUE_EMBEDDED_CHECK(client->state() == cue::PlayState::Stopped);
    return 0;
}

/// @brief 実 DLL が要求を解放した後も、Play から届く ID で親が二次元画像を復元し、解除を観測できる
int test_texture_play(const cue::Path &a_executable, const cue::Path &a_module)
{
    const cue::tests::TestPhase phase("TexturePlay");
    constexpr std::string_view k_textureId = "7a3a1152-2731-4c41-a283-1357d83f31ed";
    constexpr std::string_view k_scriptId = "6c78eb99-aee8-4602-9fba-66fa96080f99";
    cue::tests::TemporaryFiles fixture;
    CUE_EMBEDDED_CHECK(fixture.isCreated && fixture.files);
    auto path = fixture.root.join("Override.dds");
    cue::TextureData data;
    data.width = data.height = 1;
    data.bytes = {std::byte{255}, std::byte{0}, std::byte{0}, std::byte{255}};
    const auto dds = cue::encode_texture_dds(data);
    CUE_EMBEDDED_CHECK(path.has_value() && dds.has_value() &&
                       fixture.files->write_all(*path.try_value(), *dds.try_value()).has_value());
    CUE_EMBEDDED_CHECK(cue::import_texture(*fixture.files, fixture.root, *path.try_value(), k_textureId).has_value());
    const auto catalog = cue::AssetCatalog::load(*fixture.files, fixture.root);
    CUE_EMBEDDED_CHECK(catalog.has_value());

    auto source = make_scene(31);
    CUE_EMBEDDED_CHECK(source.has_value());
    auto descriptor = source.try_value()->descriptor();
    // 先頭の別 Mesh には上書きしない。描画順序が変わっても ID と配列の対応を照合する
    auto &other = descriptor.objects.back();
    other.material.reset();
    other.mesh.emplace();
    std::swap(descriptor.objects.front(), other);
    auto scene = cue::Scene::create(std::move(descriptor));
    auto created = cue::PlayClient::create({a_executable, a_module, true, 0, true, {}, fixture.root});
    CUE_EMBEDDED_CHECK(scene.has_value() && created.has_value());
    auto client = created.take_value();
    CUE_EMBEDDED_CHECK(client->start(*scene.try_value()).has_value());
    const auto wait = [&](const auto &a_ready)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
        while (std::chrono::steady_clock::now() < deadline && client->poll().has_value() &&
               client->state() != cue::PlayState::Failed)
        {
            if (a_ready())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    CUE_EMBEDDED_CHECK(wait([&] { return client->view_snapshot() && !client->view_snapshot()->textureOverrides.empty(); }));
    const auto &view = *client->view_snapshot();
    CUE_EMBEDDED_CHECK(view.textureOverrides.size() == 1 && view.render.objects.size() == 2);
    const auto &entry = view.textureOverrides.front();
    CUE_EMBEDDED_CHECK(entry.textureAssetId == k_textureId && entry.objectIndex < view.render.objectIds.size() &&
                       view.render.objectIds[entry.objectIndex] == k_cubeId &&
                       !view.render.objects[entry.objectIndex].textureOverride);
    const auto resolved = cue::load_project_texture_override(*fixture.files, *catalog.try_value(), entry.textureAssetId);
    CUE_EMBEDDED_CHECK(resolved.has_value() && (*resolved.try_value())->data.bytes == data.bytes);
    CUE_EMBEDDED_CHECK(client->set_property(k_cubeId, k_scriptId, {"mode", cue::ScriptPropertyKind::Number, 32}).has_value());
    CUE_EMBEDDED_CHECK(wait([&] { return client->view_snapshot() && client->view_snapshot()->textureOverrides.empty(); }));
    CUE_EMBEDDED_CHECK(client->stop().has_value());
    CUE_EMBEDDED_CHECK(wait([&] { return client->state() == cue::PlayState::Stopped; }));
    return 0;
}

/// @brief 不正 Snapshot / 未要求応答が親の状態へ公開されないことを検証する
int test_protocol(const cue::Path &a_fixture)
{
    for (const auto &[name, expected] :
         {std::pair{"bad-protocol-version.dll", "Play.header"},
          std::pair{"bad-view-nan.dll", "Play.view_protocol"},
          std::pair{"bad-view-count.dll", "Play.view_protocol"},
          std::pair{"bad-view-id-count.dll", "Play.view_protocol"},
          std::pair{"bad-view-material.dll", "Play.view_protocol"},
          std::pair{"bad-view-texture.dll", "Play.view_protocol"},
          std::pair{"bad-view-light-range.dll", "Play.view_protocol"},
          std::pair{"bad-view-point-shadow.dll", "Play.view_protocol"},
          std::pair{"bad-view-directional-direction.dll", "Play.view_protocol"},
          std::pair{"bad-view-spot-angle.dll", "Play.view_protocol"},
          std::pair{"bad-view-spot-shadow.dll", "Play.view_protocol"},
          std::pair{"bad-view-effect-lifetime.dll", "Play.view_protocol"},
          std::pair{"bad-view-effect-loop.dll", "Play.view_protocol"},
          std::pair{"bad-view-effect-blend.dll", "Play.view_protocol"},
          std::pair{"bad-view-request.dll", "Play.message_protocol"},
          std::pair{"bad-transform-ack.dll", "Play.transform_ack_protocol"}})
    {
        auto module = a_fixture.parent().join(name);
        auto scene = make_scene(0);
        CUE_EMBEDDED_CHECK(module.has_value() && scene.has_value());
        auto client = cue::PlayClient::create({a_fixture, module.take_value(), true, 0, true});
        CUE_EMBEDDED_CHECK(client.has_value());
        CUE_EMBEDDED_CHECK((*client.try_value())->start(*scene.try_value()).has_value());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while ((*client.try_value())->state() != cue::PlayState::Failed && std::chrono::steady_clock::now() < deadline)
        {
            CUE_EMBEDDED_CHECK((*client.try_value())->poll().has_value());
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CUE_EMBEDDED_CHECK((*client.try_value())->state() == cue::PlayState::Failed);
        const auto &error = (*client.try_value())->error();
        if (error != expected)
        {
            std::fprintf(stderr, "Embedded Play %s expected %s, received %.*s\n", name, expected,
                         static_cast<int>(error.size()), error.data());
            return 1;
        }
        CUE_EMBEDDED_CHECK(!(*client.try_value())->view_snapshot());
    }
    return 0;
}
} // namespace

/// @brief 実 PlayHost / Game DLL / Editor（既定 WARP、--hardware で実機） で埋込み表示と障害分離を検証する
int main(int a_count, char **a_arguments)
{
    const bool useHardware = a_count == 5 && std::string_view{a_arguments[4]} == "--hardware";
    CUE_EMBEDDED_CHECK(keeps_previous_play_visual());
    const bool testEffect = a_count == 5 && std::string_view{a_arguments[3]} == "--effect-play";
    CUE_EMBEDDED_CHECK(a_count == 4 || useHardware || testEffect);
    auto executable = cue::Path::create(a_arguments[1]);
    auto module = cue::Path::create(a_arguments[2]);
    if (testEffect)
    {
        const auto root = cue::Path::create(a_arguments[4]);
        CUE_EMBEDDED_CHECK(executable.has_value() && module.has_value() && root.has_value());
        return test_effect_play(*executable.try_value(), *module.try_value(), *root.try_value());
    }
    if (!useHardware && std::string_view{a_arguments[3]} == "--memory-play")
    {
        CUE_EMBEDDED_CHECK(executable.has_value() && module.has_value());
        // 正常系の検証は同一 Host で Play を 2 回開始・停止し、別 Process の姿勢を受け取る
        if (const auto failed = test_editor(*executable.try_value(), *module.try_value(), true, false))
        {
            return failed;
        }
        for (std::size_t index = 0; index < static_cast<std::size_t>(cue::CpuMemoryUse::Count); ++index)
        {
            const auto use = static_cast<cue::CpuMemoryUse>(index);
            const auto stats = cue::cpu_memory_statistics(use);
            const auto name = cue::cpu_memory_name(use);
            std::fprintf(stderr, "%.*s peak=%zu outstanding=%zu retained=%zu\n", static_cast<int>(name.size()),
                         name.data(), stats.peakAllocatedBytes, stats.allocatedBytes, stats.retainedBytes);
            CUE_EMBEDDED_CHECK(stats.pendingBytes == 0 && stats.allocatedBytes == stats.retainedBytes);
            cue::trim_cpu_memory(use);
            const auto released = cue::cpu_memory_statistics(use);
            CUE_EMBEDDED_CHECK(released.allocatedBytes == 0 && released.allocationCount == released.releaseCount);
        }
        CUE_EMBEDDED_CHECK(cue::cpu_memory_statistics(cue::CpuMemoryUse::Render).peakAllocatedBytes > 0);
        return 0;
    }
    if (!useHardware && std::string_view{a_arguments[3]} == "--decal-play")
    {
        CUE_EMBEDDED_CHECK(executable.has_value() && module.has_value());
        return test_decal_play(*executable.try_value(), *module.try_value());
    }
    auto protocol = cue::Path::create(a_arguments[3]);
    CUE_EMBEDDED_CHECK(executable.has_value() && module.has_value() && protocol.has_value());
    if (const auto failed = test_protocol(*protocol.try_value()))
    {
        return failed;
    }
    if (const auto failed = test_texture_play(*executable.try_value(), *module.try_value()))
    {
        return failed;
    }
    if (const auto failed = test_editor(*executable.try_value(), *module.try_value(), true, useHardware))
    {
        return failed;
    }
    return test_editor(*executable.try_value(), *module.try_value(), false, useHardware);
}

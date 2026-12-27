#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <Assets/AssetCatalog.h>
#include <Assets/AssetPack.h>
#include <Assets/DataTable.h>
#include <DX12/DX12Backend.h>
#include <DX12/DX12RenderDevice.h>
#include <Editor/EditorApplication.h>
#include <EditorHost/EditorHost.h>
#include <Foundation/Windows/UtfConversion.h>
#include <Platform/Windows/WindowsFileSystem.h>
#include <ProjectBuild/Windows/WindowsGameBuildService.h>

#include "../Support/DebugConnection.h"

namespace
{
using namespace std::chrono_literals;
constexpr float k_editedX = 0.25f;
constexpr std::string_view k_itemsId = "a88ba95e-8404-4a94-bcba-bc254148d401";
constexpr std::string_view k_namesId = "a88ba95e-8404-4a94-bcba-bc254148d402";
constexpr std::string_view k_enemiesId = "a88ba95e-8404-4a94-bcba-bc254148d403";
constexpr std::string_view k_testMaterial = "42fbe8a8-3fea-4a95-88a2-036674cc5161";
constexpr std::string_view k_testTexture = "2181d4af-2340-4915-88a2-4e3febc71a1b";
constexpr std::string_view k_extraMaterial = "d14be229-5030-47cb-b494-fc2bedacc06f";

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "RotateCube integration failed at %d: %s\n", __LINE__, #__VA_ARGS__);                \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

/// @brief Result の失敗を操作名と Native Code 付きで残す
template <typename T> bool succeeded(const cue::Result<T> &a_result)
{
    if (const auto *error = a_result.try_error())
    {
        std::fprintf(stderr, "%s (native %lld)\n", error->operation.c_str(), static_cast<long long>(error->nativeCode));
        return false;
    }
    return true;
}

/// @brief DTE の代わりに、Editor が起動した子へ本物の Windows Debugger を接続する
class NativeDebugIde final : public cue::IEditorIdeService
{
  public:
    /// @brief Debugger の接続先が Open Folder と同じ Workspace を使うことを確認する
    explicit NativeDebugIde(const cue::Path &a_workspace) : m_workspace(a_workspace)
    {
    }

    /// @brief Folder 起動は Debug Play から要求されない
    cue::Result<void> open_folder(const cue::Path &) override
    {
        return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "RotateCube.unexpected_open_folder"});
    }

    /// @brief Source 起動は Debug Play から要求されない
    cue::Result<void> open_source(const cue::Path &, const cue::Path &, std::uint32_t) override
    {
        return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "RotateCube.unexpected_open_source"});
    }

    /// @brief Editor が渡した PID に接続し、初回 Breakpoint を続行するまで完了を通知しない
    cue::Result<void> attach_debugger(const cue::Path &a_workspace, std::uint32_t a_processId,
                                      const cue::Path &) override
    {
        if (a_workspace.utf8() != m_workspace.utf8())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "RotateCube.debug_workspace"});
        }
        // Win32 は接続したスレッドで Debug Event を処理する。前回の接続を完全に閉じてから開始する
        stop_debugger();
        m_isAttached = false;
        m_errorOperation = nullptr;
        try
        {
            m_worker = std::jthread([this, a_processId](std::stop_token a_stop) { debug_process(a_stop, a_processId); });
        }
        catch (const std::system_error &error)
        {
            return cue::Result<void>::failure(
                {cue::ErrorCategory::PlatformFailure, "RotateCube.debug_thread", error.code().value()});
        }
        m_status.operation = cue::IdeOperation::AttachDebugger;
        m_status.state = cue::IdeState::Running;
        m_status.targetProcessId = a_processId;
        return cue::Result<void>::success();
    }

    /// @brief Editor の Frame からは接続結果だけを読み、IDE の進行状態を更新する
    cue::Result<void> poll() override
    {
        if (m_status.operation != cue::IdeOperation::AttachDebugger)
        {
            return cue::Result<void>::success();
        }
        if (const auto *operation = m_errorOperation.load())
        {
            return cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, operation, m_errorCode});
        }
        if (m_status.state == cue::IdeState::Running && m_isAttached.load())
        {
            m_status.state = cue::IdeState::Succeeded;
        }
        return cue::Result<void>::success();
    }

    /// @brief 子の停止が終わるまで Event を解放し続け、Editor の子 Process 回収へ戻す
    cue::Result<void> cancel() override
    {
        return poll();
    }

    /// @brief 子を直接終了させず、Debugger が所有する Event だけを回収する
    cue::Result<void> shutdown() override
    {
        stop_debugger();
        return poll();
    }

    /// @brief Editor が所有する Debug 要求の接続結果を返す
    const cue::IdeStatus &status() const noexcept override
    {
        return m_status;
    }

  private:
    /// @brief 実際の IDE と同様に描画を待たず、子の各スレッドの開始・終了通知を順次解放する
    void debug_process(std::stop_token a_stop, std::uint32_t a_processId) noexcept
    {
        cue::tests::DebugConnection debugger;
        if (!debugger.attach(a_processId))
        {
            report_error("RotateCube.debug_attach");
            return;
        }
        bool isAttaching = true;
        while (!a_stop.stop_requested())
        {
            if (!debugger.pump(isAttaching))
            {
                report_error("RotateCube.debug_event");
                return;
            }
            if (isAttaching && debugger.is_held())
            {
                if (!debugger.release())
                {
                    report_error("RotateCube.debug_continue");
                    return;
                }
                isAttaching = false;
                m_isAttached = true;
            }
            std::this_thread::sleep_for(1ms);
        }
    }

    /// @brief 失敗は接続ごとに一度だけ記録し、操作名と同時に直前の Win32 エラーを公開する
    void report_error(const char *a_operation) noexcept
    {
        m_errorCode = GetLastError();
        m_errorOperation = a_operation;
    }

    /// @brief DebugConnection の解放も接続元スレッドで完了させる
    void stop_debugger()
    {
        if (m_worker.joinable())
        {
            m_worker.request_stop();
            m_worker.join();
        }
    }

    cue::Path m_workspace;
    cue::IdeStatus m_status;
    std::atomic<bool> m_isAttached{false};
    DWORD m_errorCode = 0;
    std::atomic<const char *> m_errorOperation{nullptr};
    // 異常終了時も共有状態より先にスレッドを回収する
    std::jthread m_worker;
};

/// @brief Win32 の Path 引数を Cue の所有値へ変換する
cue::Path argument_path(const wchar_t *a_value)
{
    auto text = cue::utf16_to_utf8(a_value);
    auto path = text.has_value() ? cue::Path::create(*text.try_value())
                                 : cue::Result<cue::Path>::failure(*text.try_error());
    return succeeded(path) ? path.take_value() : cue::Path{};
}

/// @brief Build と Play の非同期状態を Editor の通常 Frame で進める
bool wait_editor(cue::EditorHost &a_host, const std::function<bool()> &a_ready,
                 std::chrono::seconds a_timeout = 20s)
{
    // タイムアウト時に DLL 検査、子プロセス起動、応答待ちのどこで止まったかを区別する
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + a_timeout;
    auto previous = a_host.play_state();
    std::fprintf(stderr, "Play state %d at start of wait\n", static_cast<int>(previous));
    do
    {
        const auto step = a_host.step();
        if (!succeeded(step) || !*step.try_value())
        {
            return false;
        }
        if (previous != a_host.play_state())
        {
            previous = a_host.play_state();
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start);
            std::fprintf(stderr, "Play state %d after %lld ms\n", static_cast<int>(previous),
                         static_cast<long long>(elapsed.count()));
        }
        if (a_ready())
        {
            return true;
        }
        const auto *script = a_host.script_status();
        const auto *build = a_host.game_build_status();
        if ((script && script->state == cue::EditorScriptState::Failed) ||
            (build && build->state == cue::GameBuildState::Failed) || a_host.play_state() == cue::PlayState::Failed)
        {
            break;
        }
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);

    const auto *script = a_host.script_status();
    const auto *build = a_host.game_build_status();
    std::fprintf(stderr, "Editor did not reach the expected state (Play %d)\n", int(a_host.play_state()));
    if (script && script->error)
    {
        std::fprintf(stderr, "Script: %s\n", script->error->operation.c_str());
    }
    if (build)
    {
        std::fprintf(stderr, "Build: %s\n%s\n", build->error ? build->error->operation.c_str() : "no error",
                     build->log.c_str());
    }
    return false;
}

/// @brief 実行中だけの姿勢を永続 Object ID で識別し、次の step に借用を持ち越さない
const cue::math::floatTransform *find_transform(const cue::PlayViewSnapshot &a_snapshot, std::string_view a_id)
{
    const auto found = std::ranges::find(a_snapshot.transforms, a_id, &cue::PlayObjectTransform::objectId);
    return found == a_snapshot.transforms.end() ? nullptr : &found->transform;
}

/// @brief 別の更新 Tick で Cube の回転が進み、想定する位置は保持されることを確認する
bool observe_rotation(cue::EditorHost &a_host, std::string_view a_id, bool a_isDebug, float a_expectedX)
{
    if (!wait_editor(a_host, [&]
                     {
                         const auto *script = a_host.script_status();
                         const auto *snapshot = a_host.play_view_snapshot();
                         return a_host.play_state() == cue::PlayState::Running && snapshot &&
                                snapshot->render.camera && !snapshot->render.objects.empty() &&
                                find_transform(*snapshot, a_id) &&
                                (!a_isDebug || (script && script->state == cue::EditorScriptState::Debugging));
                     }, a_isDebug ? 240s : 20s))
    {
        return false;
    }
    const auto *initial = a_host.play_view_snapshot();
    const auto tick = initial->tick;
    const auto start = *find_transform(*initial, a_id);
    if (start.position.x != a_expectedX)
    {
        std::fprintf(stderr, "Cube position X: expected %.3f, got %.3f\n", a_expectedX, start.position.x);
        return false;
    }
    return wait_editor(a_host, [&]
                       {
                           const auto *snapshot = a_host.play_view_snapshot();
                           if (!snapshot || snapshot->tick <= tick)
                           {
                               return false;
                           }
                           const auto *current = find_transform(*snapshot, a_id);
                           if (!current || current->position != start.position || current->scale != start.scale)
                           {
                               return false;
                           }
                           const auto &a = start.rotation;
                           const auto &b = current->rotation;
                           // q と -q は同じ姿勢なので内積の絶対値で比較する
                           return std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) < 0.99999f;
                       });
}

/// @brief Asset 編集の指定・解除・再指定を経て再読込した参照を検査する
bool prepare_material(cue::IFileSystem &a_files, const cue::Path &a_root)
{
    const auto png = a_root.join("Color.png");
    const auto file = a_root.join("Authored.cuemat");
    if (!succeeded(png) || !succeeded(file) ||
        !succeeded(cue::import_texture(a_files, a_root, *png.try_value(), k_testTexture)) ||
        !succeeded(cue::create_material_asset(a_files, a_root, *file.try_value(), k_testMaterial)))
    {
        return false;
    }
    for (const bool assigned : {true, false, true})
    {
        std::optional<std::string> map;
        if (assigned)
        {
            map.emplace(k_testTexture);
        }
        if (!succeeded(cue::set_material_properties(a_files, a_root, *file.try_value(), {1, 1, 1, 1}, {}, {},
                                                     nullptr, nullptr, &map)))
        {
            return false;
        }
        const auto catalog = cue::AssetCatalog::load(a_files, a_root);
        if (!succeeded(catalog))
        {
            return false;
        }
        const auto material = catalog.try_value()->material(k_testMaterial);
        if (!succeeded(material) || (*material.try_value())->baseColorTexture != map)
        {
            return false;
        }
    }
    return true;
}

/// @brief Play 子プロセスから受信した実際の描画データを調べる
bool check_authoring(const cue::PlayViewSnapshot *a_view)
{
    if (!a_view || !a_view->render.camera || a_view->render.objects.size() != 1 ||
        a_view->render.objects.front().materialId != k_testMaterial || a_view->transforms.size() != 4097)
    {
        return false;
    }
    const auto &camera = *a_view->render.camera;
    return std::abs(camera.verticalFovRadians - cue::math::degrees_to_radians(50.0f)) < 0.00001f &&
           camera.nearClip == 0.25f && camera.farClip == 200.0f;
}

/// @brief Inspector と同じ編集経路で Transform とテーブル参照を割り当て、Scene に保存する
std::string edit_cube(cue::IFileSystem &a_files, const cue::Project &a_project, bool a_testTables,
                      bool a_authoring)
{
    const auto *sceneFile = a_project.startup_scene_file();
    if (!sceneFile)
    {
        return {};
    }
    auto scene = cue::Scene::load(a_files, *sceneFile);
    if (!succeeded(scene))
    {
        return {};
    }
    const auto &objects = scene.try_value()->descriptor().objects;
    const auto cube = std::ranges::find(objects, "Cube", &cue::SceneObjectDescriptor::name);
    if (cube == objects.end() || !cube->transform || !cube->mesh || cube->scripts.empty())
    {
        return {};
    }
    std::string cameraId;
    if (a_authoring)
    {
        const auto camera = std::ranges::find(objects, "Camera", &cue::SceneObjectDescriptor::name);
        if (objects.size() != 4097 || camera == objects.end() || !camera->camera)
        {
            return {};
        }
        cameraId = camera->objectId;
    }
    const auto id = cube->objectId;
    auto transform = *cube->transform;
    auto scripts = cube->scripts;
    transform.position.x = k_editedX;
    cue::EditorApplicationConfig config;
    config.contentRoot = a_project.content_directory();
    config.sceneFile = *sceneFile;
    auto app = cue::EditorApplication::create(scene.take_value(), std::move(config));
    if (!succeeded(app))
    {
        return {};
    }
    auto &editor = **app.try_value();
    if (!succeeded(editor.select_object(id)) || !succeeded(editor.begin_transform_edit(id)) ||
        !succeeded(editor.preview_transform(transform)) || !succeeded(editor.commit_transform_edit()))
    {
        return {};
    }
    if (a_authoring)
    {
        const cue::SceneCameraDescriptor projection{cue::math::degrees_to_radians(50.0f), 0.25f, 200.0f};
        if (!succeeded(editor.set_material(id, k_testMaterial)) ||
            !succeeded(editor.set_component_values(cameraId, projection)))
        {
            return {};
        }
    }
    if (a_testTables)
    {
        auto &properties = scripts.front().properties;
        properties.push_back({"items", cue::ScriptPropertyKind::Asset, 0, false, std::string(k_itemsId)});
        properties.push_back({"names", cue::ScriptPropertyKind::Asset, 0, false, std::string(k_namesId)});
        properties.push_back({"enemies", cue::ScriptPropertyKind::Asset, 0, false, std::string(k_enemiesId)});
        if (!succeeded(editor.set_scripts(id, std::move(scripts))))
        {
            return {};
        }
    }
    if (!editor.document().is_dirty() || !succeeded(editor.save_scene(a_files, *sceneFile)) || editor.document().is_dirty())
    {
        return {};
    }
    return id;
}
} // namespace

/// @brief Project の実 DLL・Debug Play・製品 Package まで Editor の公開入口から実行する
int wmain(int a_count, wchar_t **a_arguments)
{
    const bool tablesPlayOnly = a_count == 7 && std::wstring_view(a_arguments[6]) == L"--tables-play-only";
    const bool testTables = tablesPlayOnly || (a_count == 7 && std::wstring_view(a_arguments[6]) == L"--tables");
    const bool noIk = a_count == 7 && std::wstring_view(a_arguments[6]) == L"--rig-no-ik";
    const bool rig = noIk || (a_count == 7 && std::wstring_view(a_arguments[6]) == L"--rig");
    const bool skin = a_count == 7 && std::wstring_view(a_arguments[6]) == L"--skinned-shadow";
    const bool animation = rig || skin || (a_count == 7 && std::wstring_view(a_arguments[6]) == L"--animation");
    const bool testPackage = a_count == 7 && std::wstring_view(a_arguments[6]) == L"--package";
    const bool authoring = a_count == 7 && std::wstring_view(a_arguments[6]) == L"--authoring";
    CHECK(a_count == 6 || testTables || animation || testPackage || authoring);
    const auto projectFile = argument_path(a_arguments[1]);
    CHECK(projectFile.is_absolute());
    auto files = cue::create_windows_file_system();
    CHECK(succeeded(files));
    auto project = cue::Project::load(**files.try_value(), projectFile);
    CHECK(succeeded(project) && project.try_value()->descriptor().scriptMode == cue::ProjectScriptMode::CueRuntime);
    auto &fileSystem = **files.try_value();
    const auto &contentRoot = project.try_value()->content_directory();
    if (testPackage)
    {
        // Scene から参照されないため、明示指定したときだけ製品で読める材質
        auto path = contentRoot.join("Extra.cuemat");
        const auto text = "version=1\nassetId=" + std::string(k_extraMaterial) +
                          "\ntype=Material\nbaseColor=0.5,0.25,0.125,1.0\n";
        CHECK(succeeded(path) && succeeded(fileSystem.write_all(*path.try_value(), std::as_bytes(std::span(text)))));
    }
    if (authoring)
    {
        CHECK(prepare_material(fileSystem, contentRoot));
    }
    const auto itemsCsv = contentRoot.join("Data/Items.csv");
    const auto enemiesCsv = contentRoot.join("Data/Enemies.csv");
    if (testTables)
    {
        // 最初の取り込みで登録した ID を、Inspector の参照と再取り込みで共有する
        const auto namesCsv = contentRoot.join("Data/ItemNames.csv");
        CHECK(succeeded(itemsCsv) && succeeded(namesCsv) && succeeded(enemiesCsv));
        CHECK(succeeded(cue::import_data_table(fileSystem, contentRoot, *namesCsv.try_value(), k_namesId)));
        CHECK(succeeded(cue::import_data_table(fileSystem, contentRoot, *itemsCsv.try_value(), k_itemsId, k_namesId)));
        CHECK(succeeded(cue::import_data_table(fileSystem, contentRoot, *enemiesCsv.try_value(), k_enemiesId, k_namesId)));
    }
    // 骨格検証では入力済みの 2 体を保ち、Cube 用の編集を加えない
    const auto id = animation ? std::string("Animation") : edit_cube(fileSystem, *project.try_value(), testTables, authoring);
    CHECK(!id.empty());

    auto builder = cue::create_windows_game_build_service(
        {argument_path(a_arguments[2]), argument_path(a_arguments[3]), argument_path(a_arguments[4]),
         argument_path(a_arguments[5])});
    CHECK(succeeded(builder));
    cue::EditorHostConfig config;
    config.window = {"CueEngine RotateCube Integration", {640, 480}};
    config.enableProjectOpening = true;
    config.frame = {1, false, 60};
    config.gpu.resourceFrameCount = 1;
    config.gpu.maxFramesInFlight = 1;
    config.imgui.settingsFile.clear();
    config.logging.isFileEnabled = false;
    config.logging.debugOutput = cue::DebugLogOutput::Disabled;
    auto data = project.try_value()->root().join("TestData");
    CHECK(succeeded(data));
    config.storage.dataRootOverride = data.take_value();
    config.gameBuildService = builder.take_value();
    config.ideService = std::make_unique<NativeDebugIde>(project.try_value()->ide_workspace());
    config.createBackend = [animation](cue::IFileSystem *a_files, cue::Clock &a_clock)
    {
        auto backend = cue::dx12::DX12Backend::create(animation ? cue::dx12::AdapterSelection::HardwareOnly
                                                            : cue::dx12::AdapterSelection::Warp, {}, a_files, &a_clock);
        return backend.has_value() ? cue::Result<std::unique_ptr<cue::IBackend>>::success(backend.take_value())
                                   : cue::Result<std::unique_ptr<cue::IBackend>>::failure(*backend.try_error());
    };
    cue::EditorHost host(std::move(config));
    CHECK(succeeded(host.initialize()));
    CHECK(succeeded(host.request_open_project(projectFile)));
    // ビルド済みのプロジェクトを再び開くと、DLL のメタデータ照会が非同期で始まる
    const auto readyForBuild = [&]
    {
        return host.project() && host.project()->file().utf8() == projectFile.utf8() &&
               host.play_state() != cue::PlayState::Describing && host.play_state() != cue::PlayState::Stopping &&
               (!host.script_status() || !host.script_status()->isBusy);
    };
    CHECK(wait_editor(host, readyForBuild, 120s));
    if (testPackage)
    {
        const auto checkPlan = [&](bool a_included)
        {
            if (!wait_editor(host, [&] { return host.asset_plan_status() && !host.asset_plan_status()->isBusy; }, 60s))
            {
                return false;
            }
            const auto &status = *host.asset_plan_status();
            if (!status.plan)
            {
                std::fprintf(stderr, "Asset plan: %s\n", status.error.c_str());
                return false;
            }
            const auto &entries = status.plan->entries;
            const auto entry = std::ranges::find(entries, k_extraMaterial, &cue::AssetPackageEntry::assetId);
            return entry != entries.end() && entry->isExplicit == a_included && entry->isIncluded == a_included &&
                   entry->reason == (a_included ? "explicit" : "unused") && entry->referrers.empty();
        };
        // Project 切替直後は IDE 用 Configure が同じ Build 排他を保持していることがある
        CHECK(wait_editor(host, [&] { return host.can_open_project(); }, 120s));
        CHECK(succeeded(host.request_asset_plan()));
        CHECK(!host.request_asset_plan().has_value());
        CHECK(checkPlan(false));
        CHECK(succeeded(host.request_asset_plan(cue::PackageInclusionChange{std::string(k_extraMaterial), true})));
        CHECK(checkPlan(true));
    }
    const auto saved = host.read_preview_transform(id);
    if (!animation)
    {
        CHECK(succeeded(saved) && saved.try_value()->position.x == k_editedX);
        std::puts("Editor Transform edit and reload passed");
    }

    CHECK(succeeded(host.request_game_configuration(cue::GameBuildConfiguration::Debug)));
    CHECK(wait_editor(host, readyForBuild, 120s));
    CHECK(succeeded(host.build_scripts()));
    CHECK(wait_editor(host, [&]
                      {
                          const auto *status = host.script_status();
                          return status && status->state == cue::EditorScriptState::Succeeded && readyForBuild();
                      }, 240s));
    const auto waitStopped = [&] { return wait_editor(host, [&] { return host.play_state() == cue::PlayState::Stopped; }); };
    if (animation)
    {
        CHECK(succeeded(host.start_play()));
        if (skin)
        {
            // 外部モデルの検証では対象と影の受け面を描画する。時刻は Play の確定値から読む
            std::optional<double> start;
            std::uint64_t firstRender = 0;
            const auto observed = wait_editor(host, [&]
            {
                const auto *view = host.play_view_snapshot();
                const auto progress = host.frame_progress();
                if (!view || !progress.has_value() || !view->render.camera || view->render.objects.size() < 2 ||
                    view->render.directionalLights.empty() || !view->render.directionalLights.front().castsShadow)
                {
                    return false;
                }
                const auto elapsed = view->render.animationTimeSeconds;
                if (!start)
                {
                    start = elapsed;
                    firstRender = progress.try_value()->renderedFrames;
                }
                const auto rendered = progress.try_value()->renderedFrames - firstRender;
                if (elapsed - *start < 3.0 || rendered < 20)
                {
                    return false;
                }
                std::printf("Skinned shadow ticks=%llu animation=%.3f..%.3f rendered=%llu objects=%zu\n",
                            view->tick, *start, elapsed, rendered, view->render.objects.size());
                return true;
            }, 120s);
            CHECK(succeeded(host.stop_play()) && waitStopped());
            CHECK(succeeded(host.shutdown()));
            CHECK(observed);
            return 0;
        }
        if (rig)
        {
            // 移動と接地は別々の時刻で起きるため、各条件の成立をフレームをまたいで保持する
            bool walk = false;
            bool attack = false;
            bool recovered = false;
            bool step = false;
            bool slope = false;
            bool grounded = false;
            bool blocked = true;
            bool sawRoot = false;
            bool sawFootTarget = false;
            std::uint64_t tick = 0;
            const auto observed = wait_editor(host, [&]
            {
                const auto *view = host.play_view_snapshot();
                if (!view || !view->render.camera || view->render.objects.size() < 2 || tick == view->tick)
                {
                    return false;
                }
                tick = view->tick;
                const auto &walker = view->render.objects[0];
                const auto &shorter = view->render.objects[1];
                if (!walker.animation || !shorter.animation)
                {
                    return false;
                }
                const auto &a = *walker.animation;
                const auto &b = *shorter.animation;
                const auto walking = a.playback.clip == 0 && b.playback.clip == 2;
                walk |= tick < 85 && walking;
                attack |= tick >= 85 && tick < 155 && a.playback.clip == 1 && b.playback.clip == 3;
                recovered |= tick >= 155 && walking;
                const bool hasRoot = a.motion.extractedRoot == 1 && b.motion.extractedRoot == 1;
                sawRoot |= hasRoot;
                sawFootTarget |= a.motion.feet || b.motion.feet;
                if (hasRoot && a.motion.feet && b.motion.feet)
                {
                    const auto &first = (*a.motion.feet)[0];
                    const auto &second = (*b.motion.feet)[0];
                    grounded |= first.weight > 0.9f && second.weight > 0.9f;
                    step |= first.offset[1] > 0.1f;
                    slope |= std::abs(second.normal[0]) > 0.1f;
                }
                // 壁への到着後も複数の更新を通し、押し込みがないことを確認する
                const auto x = walker.world.values[3][0];
                const auto otherX = shorter.world.values[3][0];
                if (tick >= 400)
                {
                    blocked &= x > 1.05f && x < 1.13f && otherX > 1.05f && otherX < 1.13f;
                }
                if (tick % 30 == 0)
                {
                    std::printf("Rig tick=%llu x=%.4f/%.4f clip=%u/%u\n", tick, x, otherX,
                                static_cast<unsigned>(a.playback.clip), static_cast<unsigned>(b.playback.clip));
                }
                return tick >= 450;
            }, 120s);
            std::printf("Rig tick=%llu walk=%d attack=%d return=%d step=%d slope=%d ground=%d wall=%d\n",
                        tick, walk, attack, recovered, step, slope, grounded, blocked);
            CHECK(succeeded(host.stop_play()) && waitStopped());
            CHECK(succeeded(host.shutdown()));
            CHECK(observed && walk && attack && recovered && sawRoot && blocked);
            if (noIk)
            {
                CHECK(!sawFootTarget);
            }
            else
            {
                CHECK(step && slope && grounded);
            }
            return 0;
        }
        // 実際に Play IPC を通った描画用 Snapshot で確認する。フレーム落ちで Tick が飛んでもよい
        bool independent = false, paused = false, resumed = false, blend = false, action = false, returned = false;
        std::uint64_t last = 0;
        const bool finished = wait_editor(host, [&]
        {
            const auto *view = host.play_view_snapshot();
            if (!view || !view->render.camera || view->render.objects.size() < 2 || last == view->tick)
            {
                return false;
            }
            last = view->tick;
            const auto &objects = view->render.objects;
            if (objects[0].animation && objects[1].animation)
            {
                const auto &first = *objects[0].animation;
                const auto &second = *objects[1].animation;
                independent |= first.playback.clip != second.playback.clip &&
                               first.playback.speed != second.playback.speed;
                paused |= !second.playback.isPlaying;
                resumed |= paused && second.playback.isPlaying;
                blend |= first.playback.fromClip.has_value() || first.motion.runWeight > 0.0f;
                action |= first.motion.actionLayer.has_value();
                returned |= action && !first.motion.actionLayer.has_value();
                if (last % 10 == 0)
                {
                    std::printf("Animation tick=%llu clip=%u run=%.3f action=%d second=%u playing=%d\n", last,
                                first.playback.clip, first.motion.runWeight, first.motion.actionLayer.has_value(),
                                second.playback.clip, second.playback.isPlaying);
                }
            }
            return last >= 275;
        }, 120s);
        std::printf("Animation end=%llu independent=%d paused=%d resumed=%d blend=%d action=%d returned=%d\n",
                    last, independent, paused, resumed, blend, action, returned);
        CHECK(succeeded(host.stop_play()) && waitStopped());
        CHECK(succeeded(host.shutdown()));
        CHECK(finished && independent && paused && resumed && blend && action && returned);
        return 0;
    }
    if (testTables)
    {
        // 子プロセスが不正な割当を拒否した後でも、設定を直せば同じ Editor から再生できる
        const auto inputFile = contentRoot.join("InputSettings.cueinput");
        CHECK(succeeded(inputFile));
        constexpr std::string_view invalidInput = "formatVersion=2\n";
        constexpr std::string_view validInput = "formatVersion=1\nSpace=Space,1,0\n";
        CHECK(succeeded(fileSystem.replace_file(*inputFile.try_value(), std::as_bytes(std::span(invalidInput)))));
        CHECK(succeeded(host.start_play()));
        CHECK(wait_editor(host, [&] { return host.play_state() == cue::PlayState::Failed; }));
        CHECK(!host.play_view_snapshot());
        CHECK(succeeded(fileSystem.replace_file(*inputFile.try_value(), std::as_bytes(std::span(validInput)))));
    }
    CHECK(succeeded(host.start_play()) && observe_rotation(host, id, false, testTables ? 0.12f : k_editedX));
    CHECK(!authoring || check_authoring(host.play_view_snapshot()));
    CHECK(succeeded(host.stop_play()) && waitStopped());
    std::puts("Editor Play rotation passed");
    if (authoring)
    {
        // Debug Play が復元後に削除する前に、製品用の保存先を変更していないことも確認する
        auto local = fileSystem.local_data_directory();
        CHECK(succeeded(local));
        const auto relative = project.try_value()->descriptor().projectId + "/7.cuesave";
        const auto playPath = local.try_value()->join("CuePlaySaves/" + relative);
        const auto productPath = local.try_value()->join("CueSaves/" + relative);
        CHECK(succeeded(playPath) && succeeded(productPath));
        const auto play = fileSystem.exists(*playPath.try_value());
        const auto product = fileSystem.exists(*productPath.try_value());
        CHECK(succeeded(play) && *play.try_value() && succeeded(product) && !*product.try_value());
    }
    if (testTables)
    {
        constexpr std::string_view updatedItems = "id,name_key,attack,price\niron_sword,item.iron_sword.name,15,300\n";
        const auto contents = std::as_bytes(std::span{updatedItems.data(), updatedItems.size()});
        CHECK(succeeded(fileSystem.replace_file(*itemsCsv.try_value(), contents)));
        CHECK(succeeded(host.import_table_csv(*itemsCsv.try_value())));
        constexpr std::string_view updatedEnemies =
            "id,name_key,hp,attack,attack_interval_ms\nslime,enemy.slime.name,35,3,750\n";
        const auto enemyContents = std::as_bytes(std::span{updatedEnemies.data(), updatedEnemies.size()});
        CHECK(succeeded(fileSystem.replace_file(*enemiesCsv.try_value(), enemyContents)));
        CHECK(succeeded(host.import_table_csv(*enemiesCsv.try_value())));
        CHECK(succeeded(host.start_play()) && observe_rotation(host, id, false, 0.15f));
        CHECK(succeeded(host.stop_play()) && waitStopped());
        std::puts("Editor Play table reimport passed: item attack 12 -> 15 and enemy HP 32 -> 35 with bilingual names");

        // CSV だけを更新すると Play と Cook の両方が拒否し、再取り込み後は同じ参照から新しい値を読める
        constexpr std::string_view nextItems = "id,name_key,attack,price\niron_sword,item.iron_sword.name,17,300\n";
        constexpr std::string_view nextEnemies =
            "id,name_key,hp,attack,attack_interval_ms\nslime,enemy.slime.name,37,3,750\n";
        CHECK(succeeded(fileSystem.replace_file(*itemsCsv.try_value(), std::as_bytes(std::span(nextItems)))));
        CHECK(succeeded(fileSystem.replace_file(*enemiesCsv.try_value(), std::as_bytes(std::span(nextEnemies)))));
        CHECK(succeeded(host.start_play()));
        CHECK(wait_editor(host, [&] { return host.play_state() == cue::PlayState::Failed; }));
        CHECK(!host.play_view_snapshot());
        const auto stale = cue::cook_data_tables(fileSystem, contentRoot);
        CHECK(!stale.has_value() && stale.try_error()->operation.find("Items.csv") != std::string::npos &&
              stale.try_error()->operation.find("Reimport Table") != std::string::npos);
        CHECK(succeeded(host.import_table_csv(*itemsCsv.try_value())));
        CHECK(succeeded(host.import_table_csv(*enemiesCsv.try_value())));
        CHECK(succeeded(host.start_play()) && observe_rotation(host, id, false, 0.17f));
        CHECK(succeeded(host.stop_play()) && waitStopped());
        std::puts("Play and Cook rejected stale CSV files. Play read attack 17 and HP 37 after reimport.");
    }

    const auto debugX = authoring ? 0.5f : (testTables ? 0.17f : k_editedX);
    CHECK(succeeded(host.debug_play()) && observe_rotation(host, id, true, debugX));
    CHECK(!authoring || check_authoring(host.play_view_snapshot()));
    CHECK(succeeded(host.stop_play()) && waitStopped());
    const auto afterPlay = host.read_preview_transform(id);
    CHECK(succeeded(afterPlay) && afterPlay.try_value()->position == saved.try_value()->position &&
          afterPlay.try_value()->rotation == saved.try_value()->rotation &&
          afterPlay.try_value()->scale == saved.try_value()->scale);
    std::puts("Editor Debug Play rotation and edit isolation passed");

    // 別に製品ビルドを検証する場合も、通常 Play、Debug Play と編集値の隔離を全て通す
    if (tablesPlayOnly)
    {
        CHECK(succeeded(host.shutdown()));
        return 0;
    }
    CHECK(succeeded(host.request_game_build({"Windows", "x64", cue::GameBuildConfiguration::Release})));
    CHECK(!host.has_pending_game_build_confirmation());
    CHECK(wait_editor(host, [&]
                      {
                          const auto *status = host.game_build_status();
                          return status && status->purpose == cue::GameBuildPurpose::App &&
                                 status->state == cue::GameBuildState::Succeeded;
                      }, 600s));
    if (authoring)
    {
        const auto path = host.game_build_status()->outputDirectory.join(cue::k_gameAssetPack);
        CHECK(succeeded(path));
        auto pack = cue::AssetPack::open(fileSystem, *path.try_value());
        CHECK(succeeded(pack));
        const auto material = pack.try_value()->read_material(k_testMaterial, {});
        CHECK(succeeded(material) && material.try_value()->baseColorTexture == k_testTexture);
        const auto image = pack.try_value()->read_texture(k_testTexture);
        CHECK(succeeded(image) && image.try_value()->width == 1 && image.try_value()->height == 1);
        std::puts("Play/Debug Play save restore, camera, object 4097 and packaged Base Color passed");
    }
    if (testPackage)
    {
        // 一覧の表示だけでなく、出荷先に書かれた実際の Pack の内容を照合する
        auto path = host.game_build_status()->outputDirectory.join(cue::k_gameAssetPack);
        CHECK(succeeded(path));
        auto pack = cue::AssetPack::open(fileSystem, *path.try_value());
        CHECK(succeeded(pack) && succeeded(pack.try_value()->read_material(k_extraMaterial, {})));
    }
    CHECK(succeeded(host.shutdown()));
    std::puts("Editor Release App build passed");
    return 0;
}

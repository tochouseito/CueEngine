#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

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
        if (!m_debugger.attach(a_processId))
        {
            return cue::Result<void>::failure(
                {cue::ErrorCategory::PlatformFailure, "RotateCube.debug_attach", GetLastError()});
        }
        m_status.operation = cue::IdeOperation::AttachDebugger;
        m_status.state = cue::IdeState::Running;
        m_status.targetProcessId = a_processId;
        return cue::Result<void>::success();
    }

    /// @brief Debug Event を解放し、子の Script 開始と正常終了を妨げない
    cue::Result<void> poll() override
    {
        if (m_status.operation != cue::IdeOperation::AttachDebugger)
        {
            return cue::Result<void>::success();
        }
        const bool isAttaching = m_status.state == cue::IdeState::Running;
        if (!m_debugger.pump(isAttaching))
        {
            return cue::Result<void>::failure(
                {cue::ErrorCategory::PlatformFailure, "RotateCube.debug_event", GetLastError()});
        }
        if (isAttaching && m_debugger.is_held())
        {
            if (!m_debugger.release())
            {
                return cue::Result<void>::failure(
                    {cue::ErrorCategory::PlatformFailure, "RotateCube.debug_continue", GetLastError()});
            }
            m_status.state = cue::IdeState::Succeeded;
        }
        return cue::Result<void>::success();
    }

    /// @brief 保留中の Debug Event だけを解放し、Editor の子 Process 回収へ戻す
    cue::Result<void> cancel() override
    {
        return poll();
    }

    /// @brief 子を直接終了させず、Debugger が所有する Event だけを回収する
    cue::Result<void> shutdown() override
    {
        return poll();
    }

    /// @brief Editor が所有する Debug 要求の接続結果を返す
    const cue::IdeStatus &status() const noexcept override
    {
        return m_status;
    }

  private:
    cue::Path m_workspace;
    cue::tests::DebugConnection m_debugger;
    cue::IdeStatus m_status;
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
    const auto deadline = std::chrono::steady_clock::now() + a_timeout;
    do
    {
        const auto step = a_host.step();
        if (!succeeded(step) || !*step.try_value())
        {
            return false;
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

/// @brief Inspector と同じ編集経路で Transform とテーブル参照を割り当て、Scene に保存する
std::string edit_cube(cue::IFileSystem &a_files, const cue::Project &a_project, bool a_testTables)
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
    const bool testTables = a_count == 7 && std::wstring_view(a_arguments[6]) == L"--tables";
    CHECK(a_count == 6 || testTables);
    const auto projectFile = argument_path(a_arguments[1]);
    CHECK(projectFile.is_absolute());
    auto files = cue::create_windows_file_system();
    CHECK(succeeded(files));
    auto project = cue::Project::load(**files.try_value(), projectFile);
    CHECK(succeeded(project) && project.try_value()->descriptor().scriptMode == cue::ProjectScriptMode::NativeCpp);
    auto &fileSystem = **files.try_value();
    const auto &contentRoot = project.try_value()->content_directory();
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
    const auto id = edit_cube(fileSystem, *project.try_value(), testTables);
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
    config.createBackend = [](cue::IFileSystem *a_files, cue::Clock &a_clock)
    {
        auto backend = cue::dx12::DX12Backend::create(cue::dx12::AdapterSelection::Warp, {}, a_files, &a_clock);
        return backend.has_value() ? cue::Result<std::unique_ptr<cue::IBackend>>::success(backend.take_value())
                                   : cue::Result<std::unique_ptr<cue::IBackend>>::failure(*backend.try_error());
    };
    cue::EditorHost host(std::move(config));
    CHECK(succeeded(host.initialize()));
    CHECK(succeeded(host.request_open_project(projectFile)));
    CHECK(wait_editor(host, [&] { return host.project() && host.project()->file().utf8() == projectFile.utf8(); }));
    const auto saved = host.read_preview_transform(id);
    CHECK(succeeded(saved) && saved.try_value()->position.x == k_editedX);
    std::puts("Editor Transform edit and reload passed");

    CHECK(succeeded(host.request_game_configuration(cue::GameBuildConfiguration::Debug)));
    CHECK(succeeded(host.build_scripts()));
    CHECK(wait_editor(host, [&]
                      {
                          const auto *status = host.script_status();
                          return status && status->state == cue::EditorScriptState::Succeeded;
                      }, 240s));
    const auto waitStopped = [&] { return wait_editor(host, [&] { return host.play_state() == cue::PlayState::Stopped; }); };
    CHECK(succeeded(host.start_play()) && observe_rotation(host, id, false, testTables ? 0.12f : k_editedX));
    CHECK(succeeded(host.stop_play()) && waitStopped());
    std::puts("Editor Play rotation passed");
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
    }

    CHECK(succeeded(host.debug_play()) && observe_rotation(host, id, true, testTables ? 0.15f : k_editedX));
    CHECK(succeeded(host.stop_play()) && waitStopped());
    const auto afterPlay = host.read_preview_transform(id);
    CHECK(succeeded(afterPlay) && afterPlay.try_value()->position == saved.try_value()->position &&
          afterPlay.try_value()->rotation == saved.try_value()->rotation &&
          afterPlay.try_value()->scale == saved.try_value()->scale);
    std::puts("Editor Debug Play rotation and edit isolation passed");

    CHECK(succeeded(host.request_game_build({"Windows", "x64", cue::GameBuildConfiguration::Release})));
    CHECK(!host.has_pending_game_build_confirmation());
    CHECK(wait_editor(host, [&]
                      {
                          const auto *status = host.game_build_status();
                          return status && status->purpose == cue::GameBuildPurpose::App &&
                                 status->state == cue::GameBuildState::Succeeded;
                      }, 600s));
    CHECK(succeeded(host.shutdown()));
    std::puts("Editor Release App build passed");
    return 0;
}

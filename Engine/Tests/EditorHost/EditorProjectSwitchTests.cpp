#include <EditorHost/EditorHost.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <DX12/DX12Backend.h>
#include <DX12/DX12PipelineManager.h>
#include <DX12/DX12RenderDevice.h>
#include <Project/Project.h>

#include "../Scene/SceneFixtures.h"
#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"
#include "../Support/TestPhase.h"
#include "../Support/WarpShaderCache.h"

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "Editor Project Switch failed at %d: %s\n", __LINE__, #__VA_ARGS__);                  \
            return __LINE__;                                                                                           \
        }                                                                                                              \
    } while (false)

/// @brief Test Root 内で固定した相対配置を組み立てる
cue::Path joined(const cue::Path &a_root, std::string_view a_relative)
{
    auto result = a_root.join(a_relative);
    return result.has_value() ? result.take_value() : cue::Path{};
}

/// @brief Test が所有する入力だけを原子的に書き込む
bool write(cue::IFileSystem &a_files, const cue::Path &a_file, std::string_view a_text)
{
    return a_files.replace_file(a_file, std::as_bytes(std::span(a_text.data(), a_text.size()))).has_value();
}

/// @brief 保存確認の前後で Scene File が変更されたか比較する
std::string read(cue::IFileSystem &a_files, const cue::Path &a_file)
{
    auto bytes = a_files.read_all(a_file, 65536);
    if (!bytes.has_value())
    {
        return {};
    }
    const auto &data = *bytes.try_value();
    return std::string(data.empty() ? "" : reinterpret_cast<const char *>(data.data()), data.size());
}

/// @brief 通常の Scene Fixture に Cube と Camera を加え、切替前後も実描画 Snapshot を使う
std::string render_scene(std::string_view a_name)
{
    auto text = cue::tests::scene_replaced("name=RotateCube", "name=" + std::string(a_name));
    text.replace(0, std::string_view("formatVersion=1").size(), "formatVersion=2");
    text += "mesh.assetId=cue://engine/mesh/cube\n\n"
            "[object 1f533c49-d416-47ea-98c1-026822b1e6ed]\nname=Camera\nactive=true\n"
            "transform.position=0,0,12\ntransform.rotation=0,0,0,1\ntransform.scale=1,1,1\n"
            "camera.projection=perspective\ncamera.fovYRadians=1.04719758\ncamera.near=0.1\ncamera.far=1000\n";
    return text;
}

/// @brief Game Process を作らず、旧 Project の Build 結果の失効と Busy 判定を観測する
class BuildFixture final : public cue::IGameBuildService
{
  public:
    /// @brief この Fixture では外部 Build を要求しない
    cue::Result<void> start(const cue::Project &, const cue::GameBuildTarget &) override
    {
        return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.unexpected_build"});
    }
    /// @brief Script 作成後の構成生成要求を記録する
    cue::Result<void> start(const cue::Project &a_project, const cue::GameBuildTarget &a_target,
                            cue::GameBuildPurpose a_purpose) override
    {
        ++configureRequests;
        if (a_purpose != cue::GameBuildPurpose::IdeProject || failConfigure)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.configure_rejected"});
        }
        current = {};
        current.state = cue::GameBuildState::Configuring;
        current.target = a_target;
        current.purpose = a_purpose;
        current.workspaceDirectory = a_project.root();
        return cue::Result<void>::success();
    }
    /// @brief Host が状態を観測しても Test の注入値を進めない
    cue::Result<void> poll() override
    {
        return cue::Result<void>::success();
    }
    /// @brief 停止要求だけを記録し、新しい Project へ Build を持ち越さない
    cue::Result<void> cancel() override
    {
        ++cancellations;
        current.state = cue::GameBuildState::Cancelled;
        return cue::Result<void>::success();
    }
    /// @brief 起動できない旧成果物を呼んだ場合に検証を失敗させる
    cue::Result<void> launch() override
    {
        ++launches;
        return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.unexpected_launch"});
    }
    /// @brief 静止中だけ表示結果を消し、失敗注入では旧状態を保持する
    cue::Result<void> reset_project() override
    {
        if (failReset || current.state == cue::GameBuildState::Configuring ||
            current.state == cue::GameBuildState::Building || current.isApplicationRunning)
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "Test.reset_busy"});
        current = {};
        ++resets;
        return cue::Result<void>::success();
    }
    /// @brief この Fixture に回収すべき Process はない
    cue::Result<void> shutdown() override
    {
        return cue::Result<void>::success();
    }
    /// @brief Main Thread 上の Test が次の要求まで観測する
    const cue::GameBuildStatus &status() const noexcept override
    {
        return current;
    }
    cue::GameBuildStatus current;
    unsigned resets = 0;
    unsigned launches = 0;
    unsigned configureRequests = 0;
    unsigned cancellations = 0;
    bool failReset = false;
    bool failConfigure = false;
};

/// @brief Project と Scene を独立 Directory へ作り、破損・版不一致も入力だけで再現する
bool make_project(cue::IFileSystem &a_files, const cue::Path &a_root, std::string_view a_name, std::string_view a_id,
                  std::string_view a_scene, bool a_isWrongVersion = false, bool a_hasGameTarget = false)
{
    if (!a_files.create_directories(joined(a_root, "Source")).has_value() ||
        !a_files.create_directories(joined(a_root, "Content/Scenes")).has_value())
        return false;
    const auto descriptor =
        std::string(a_isWrongVersion ? "formatVersion=2\nengineVersion=999.0.0\n" : "formatVersion=1\n") +
        "projectId=" + std::string(a_id) + "\nname=" + std::string(a_name) +
        "\napplicationName=SwitchFixture\nscriptMode=cue-runtime\nsourceRoot=Source\ncontentRoot=Content\n"
        "startupScene=Scenes/Start.cuescene\n" +
        std::string(a_hasGameTarget ? "gameTarget=SwitchFixtureGame\n" : "");
    return write(a_files, joined(a_root, "Source/CMakeLists.txt"), "# Project switch fixture\n") &&
           write(a_files, joined(a_root, "Content/Scenes/Start.cuescene"), a_scene) &&
           write(a_files, joined(a_root, "Project.cueproj"), descriptor);
}

/// @brief 順に起動する Host の設定と累計を保持し、Device と PSO は各 Host に所有させる
struct SwitchGraphics final
{
    cue::dx12::AdapterSelection adapter;
    cue::Path shaderCache;
    const cue::dx12::DX12PipelineManager *pipelines = nullptr;
    cue::dx12::PipelineCacheStats totals{};

    /// @brief Host が Backend を破棄する前に統計を回収し、次の起動に参照を持ち越さない
    [[nodiscard]] cue::Result<void> shutdown(cue::EditorHost &a_host)
    {
        if (!pipelines)
        {
            return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "ProjectSwitch.no_pipeline_manager"});
        }
        const auto stats = pipelines->cache_stats();
        pipelines = nullptr;
        totals.shaderCompilations += stats.shaderCompilations;
        totals.shaderDiskHits += stats.shaderDiskHits;
        totals.shaderCompileNanoseconds += stats.shaderCompileNanoseconds;
        totals.pipelineMisses += stats.pipelineMisses;
        return a_host.shutdown();
    }
};

/// @brief 外部入力・Logger 出力を分離し、選択した Adapter の Worker / Single 構成を同じ契約で作る
cue::EditorHostConfig host_config(cue::tests::TemporaryFiles &a_fixture, bool a_useWorkers, SwitchGraphics &a_graphics,
                                  std::unique_ptr<cue::IFileSystem> a_files)
{
    cue::EditorHostConfig config;
    config.window = {"CueEngine Project Switch Test", {320, 180}};
    config.enableProjectOpening = true;
    config.frame.maxFps = 0;
    config.gpu.resourceFrameCount = a_useWorkers ? 2 : 1;
    config.gpu.maxFramesInFlight = config.gpu.resourceFrameCount;
    config.fileSystem = std::move(a_files);
    config.imgui.settingsFile.clear();
    config.logging.isFileEnabled = false;
    config.logging.debugOutput = cue::DebugLogOutput::Disabled;
    config.storage.dataRootOverride = joined(a_fixture.root, "Data");
    config.storage.logsOverride = joined(a_fixture.root, "Logs");
    // 明示指定のある WARP 試験だけ DXIL を共有し、未指定時は従来の一時領域に閉じ込める
    config.storage.shaderCacheOverride =
        a_graphics.shaderCache.is_empty() ? joined(a_fixture.root, "ShaderCache") : a_graphics.shaderCache;
    config.storage.psoCacheOverride = joined(a_fixture.root, "PsoCache");
    config.createBackend = [&a_graphics](cue::IFileSystem *a_files, cue::Clock &a_clock)
    {
        auto backend = cue::dx12::DX12Backend::create(a_graphics.adapter, {}, a_files, &a_clock);
        if (!backend.has_value())
        {
            return cue::Result<std::unique_ptr<cue::IBackend>>::failure(*backend.try_error());
        }
        const auto *resources = (*backend.try_value())->get_resource_context();
        if (!resources)
        {
            return cue::Result<std::unique_ptr<cue::IBackend>>::failure(
                {cue::ErrorCategory::InvalidState, "ProjectSwitch.no_resource_context"});
        }
        a_graphics.pipelines = &resources->get_pipeline_manager();
        return cue::Result<std::unique_ptr<cue::IBackend>>::success(backend.take_value());
    };
    return config;
}

/// @brief 切替予約の公開と旧 Snapshot の消費を実 Frame で進める
bool step_frames(cue::EditorHost &a_host, unsigned a_count = 6)
{
    for (unsigned index = 0; index != a_count; ++index)
    {
        auto result = a_host.step();
        if (!result.has_value() || !*result.try_value())
        {
            return false;
        }
    }
    return true;
}

/// @brief 未選択から複数 Project を再読込し、失敗・Busy・旧 Build の失効を確認する
int test_switching(SwitchGraphics &a_graphics, bool a_useWorkers)
{
    const cue::tests::TestPhase phase(a_useWorkers ? "Workers.Switch" : "Single.Switch");
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto firstRoot = joined(fixture.root, "A");
    const auto secondRoot = joined(fixture.root, "B");
    const auto brokenRoot = joined(fixture.root, "Broken");
    const auto wrongRoot = joined(fixture.root, "WrongVersion");
    CHECK(make_project(files, firstRoot, "Project A", "7f533c49-d416-47ea-98c1-026822b1e6ed",
                       render_scene("RotateCube"), false, true));
    const auto secondScene = render_scene("Project B Scene");
    CHECK(
        make_project(files, secondRoot, "Project B", "8f533c49-d416-47ea-98c1-026822b1e6ed", secondScene, false, true));
    CHECK(make_project(files, brokenRoot, "Broken", "9f533c49-d416-47ea-98c1-026822b1e6ed", "broken scene\n"));
    CHECK(
        make_project(files, wrongRoot, "Wrong", "af533c49-d416-47ea-98c1-026822b1e6ed", cue::tests::k_sceneText, true));
    const auto first = joined(firstRoot, "Project.cueproj");
    const auto second = joined(secondRoot, "Project.cueproj");
    auto probe = std::make_unique<cue::tests::FileSystemProbe>(files);
    auto *observedFiles = probe.get();
    auto builder = std::make_unique<BuildFixture>();
    auto *observedBuild = builder.get();
    auto config = host_config(fixture, a_useWorkers, a_graphics, std::move(probe));
    config.gameBuildService = std::move(builder);
    cue::EditorHost host(std::move(config));
    CHECK(!host.request_open_project(first).has_value());
    CHECK(host.initialize().has_value());
    CHECK(!host.project() && !host.scene() && host.can_open_project());
    CHECK(!host.has_preview() && !host.preview_instance());
    CHECK(!host.run_game().has_value());
    CHECK(step_frames(host));
    CHECK(!host.project() && !host.scene() && !host.has_preview() && !host.preview_instance());

    bool rejected = false;
    std::thread other(
        [&]()
        {
            rejected = !host.request_open_project(first).has_value() && !host.can_open_project() &&
                       !host.has_pending_project_confirmation();
        });
    other.join();
    CHECK(rejected && !host.project());
    CHECK(host.request_open_project(first).has_value());
    CHECK(!host.has_pending_project_confirmation());
    CHECK(step_frames(host));
    CHECK(host.project() && host.project()->file().utf8() == first.utf8() && host.scene());
    CHECK(host.scene()->descriptor().name == "RotateCube");
    CHECK(observedBuild->configureRequests == 1 && observedBuild->current.purpose == cue::GameBuildPurpose::IdeProject &&
          observedBuild->current.workspaceDirectory.utf8() == firstRoot.utf8());
    const auto firstScene = host.scene()->serialize();
    CHECK(firstScene.has_value());
    // Game の構成は Scene / Project の正本と独立し、Project ごとのローカル設定として保持する
    const auto descriptorBefore = read(files, first);
    CHECK(host.game_configuration() == cue::GameBuildConfiguration::Development);
    CHECK(host.can_select_game_configuration());
    CHECK(host.request_game_configuration(cue::GameBuildConfiguration::Debug).has_value());
    CHECK(host.game_configuration() == cue::GameBuildConfiguration::Debug);
    CHECK(!host.request_game_configuration(static_cast<cue::GameBuildConfiguration>(99)).has_value());
    CHECK(host.game_configuration() == cue::GameBuildConfiguration::Debug);
    CHECK(read(files, first) == descriptorBefore);
    CHECK(observedBuild->current.state == cue::GameBuildState::Configuring);
    observedBuild->current.state = cue::GameBuildState::Succeeded;
    // Source の作成は文書や製品 Target を変更せず、同名作成と不正名を拒否する
    CHECK(write(files, joined(firstRoot, "Source/CMakeLists.txt"), "cue_add_game_scripts(SwitchFixtureGame)\n"));
    CHECK(write(files, joined(firstRoot, "Source/Existing.cs"), "// Existing script\n"));
    CHECK(write(files, joined(firstRoot, "Source/ScriptSources.cueide"),
                "formatVersion=2\nscript.game.Existing=Existing.cs\nregistration.game.Existing=Existing\n"));
    CHECK(host.request_script_creation("CreatedScript").has_value());
    CHECK(observedBuild->configureRequests == 2);
    CHECK(observedBuild->current.purpose == cue::GameBuildPurpose::IdeProject);
    CHECK(observedBuild->current.target.configuration == cue::GameBuildConfiguration::Debug);
    CHECK(!host.request_script_creation("DuringConfigure").has_value());
    observedBuild->current.state = cue::GameBuildState::Succeeded;
    CHECK(!host.request_script_creation("CreatedScript").has_value());
    CHECK(!host.request_script_creation("../Escape").has_value());
    CHECK(observedBuild->configureRequests == 2);
    CHECK(read(files, joined(firstRoot, "Source/CreatedScript.cs")).find("class CreatedScript : Behaviour") !=
          std::string::npos);
    // 構成生成を開始できない場合にも確定した Script と登録を保持する
    observedBuild->failConfigure = true;
    CHECK(host.request_script_creation("SavedScript").has_value());
    CHECK(observedBuild->configureRequests == 3);
    CHECK(read(files, joined(firstRoot, "Source/ScriptSources.cueide")).find("script.game.SavedScript=SavedScript.cs") !=
          std::string::npos);
    CHECK(read(files, joined(firstRoot, "Source/SavedScript.cs")).find("class SavedScript : Behaviour") !=
          std::string::npos);
    observedBuild->failConfigure = false;
    auto afterConfiguration = host.scene()->serialize();
    CHECK(afterConfiguration.has_value() && *afterConfiguration.try_value() == *firstScene.try_value());

    // 不正な候補の失敗は現在の Project、Document、Build 結果を変更しない
    CHECK(!host.request_open_project(joined(brokenRoot, "Project.cueproj")).has_value());
    CHECK(!host.request_open_project(joined(wrongRoot, "Project.cueproj")).has_value());
    // 旧方式への切替は開いている Project と編集内容を破棄する前に拒否する
    const auto legacyFile = joined(wrongRoot, "Legacy.cueproj");
    auto descriptor = read(files, first);
    descriptor.erase(descriptor.find("scriptMode="), std::string_view("scriptMode=cue-runtime\n").size());
    for (const auto *mode : {"", "scriptMode=native-cpp\n"})
    {
        CHECK(write(files, legacyFile, descriptor + mode));
        auto denied = host.request_open_project(legacyFile);
        CHECK(!denied.has_value() && denied.try_error()->operation == "EditorHost.script_migration_required");
        CHECK(host.project() && host.project()->file().utf8() == first.utf8());
        CHECK(read(files, legacyFile) == descriptor + mode);
    }
    CHECK(!host.request_open_project(joined(fixture.root, "Missing.cueproj")).has_value());
    observedFiles->failedFilename = "Start.cuescene";
    CHECK(!host.request_open_project(second).has_value());
    observedFiles->failedFilename.clear();
    CHECK(host.project()->file().utf8() == first.utf8());
    const auto afterFailures = host.scene()->serialize();
    CHECK(afterFailures.has_value() && *afterFailures.try_value() == *firstScene.try_value());
    CHECK(step_frames(host));

    for (const auto state : {cue::GameBuildState::Configuring, cue::GameBuildState::Building})
    {
        observedBuild->current.state = state;
        observedBuild->current.purpose = cue::GameBuildPurpose::ScriptModule;
        CHECK(!host.can_open_project() && !host.request_open_project(second).has_value());
        CHECK(!host.can_select_game_configuration() &&
              !host.request_game_configuration(cue::GameBuildConfiguration::Release).has_value());
        CHECK(host.project()->file().utf8() == first.utf8());
    }
    observedBuild->current = {};
    observedBuild->current.isApplicationRunning = true;
    CHECK(!host.can_open_project() && !host.request_open_project(second).has_value());
    observedBuild->current = {};
    observedBuild->current.state = cue::GameBuildState::Succeeded;
    observedBuild->current.log = "old Project log";
    observedBuild->current.executable = joined(firstRoot, "OldApp.exe");
    CHECK(host.can_open_project() && host.request_open_project(second).has_value());
    CHECK(step_frames(host));
    CHECK(host.project()->file().utf8() == second.utf8() && host.scene()->descriptor().name == "Project B Scene");
    CHECK(host.game_configuration() == cue::GameBuildConfiguration::Development);
    CHECK(observedBuild->resets >= 2 && observedBuild->configureRequests == 4 &&
          observedBuild->current.purpose == cue::GameBuildPurpose::IdeProject &&
          observedBuild->current.workspaceDirectory.utf8() == secondRoot.utf8());
    observedBuild->current.state = cue::GameBuildState::Succeeded;
    CHECK(host.request_game_configuration(cue::GameBuildConfiguration::Release).has_value());
    CHECK(observedBuild->current.log.empty() && observedBuild->current.executable.utf8().empty());
    CHECK(!host.run_game().has_value() && observedBuild->launches == 0);

    CHECK(host.request_open_project(first).has_value() && step_frames(host));
    CHECK(host.project()->file().utf8() == first.utf8() && host.scene()->descriptor().name == "RotateCube");
    CHECK(host.game_configuration() == cue::GameBuildConfiguration::Debug);
    observedBuild->current.state = cue::GameBuildState::Succeeded;
    // 同じ Project の再選択も新しい入力を読み、以前の Scene 値を再利用しない
    CHECK(write(files, joined(firstRoot, "Content/Scenes/Start.cuescene"), render_scene("Reloaded A")));
    CHECK(host.request_open_project(first).has_value() && step_frames(host));
    CHECK(host.scene()->descriptor().name == "Reloaded A");
    CHECK(a_graphics.shutdown(host).has_value());
    CHECK(!host.can_open_project() && !host.request_open_project(second).has_value());
    auto reopenedConfig = host_config(fixture, a_useWorkers, a_graphics, nullptr);
    cue::EditorHost reopened(std::move(reopenedConfig));
    CHECK(reopened.initialize().has_value());
    CHECK(reopened.request_open_project(first).has_value() && step_frames(reopened));
    CHECK(reopened.game_configuration() == cue::GameBuildConfiguration::Debug);
    CHECK(a_graphics.shutdown(reopened).has_value());
    return 0;
}

/// @brief 未保存の旧 Document を保存・破棄・取消した場合だけ切替が進むことを確認する
int test_dirty_document(SwitchGraphics &a_graphics, bool a_useWorkers, bool a_shouldSave)
{
    const cue::tests::TestPhase phase(a_useWorkers ? (a_shouldSave ? "Workers.Save" : "Workers.Discard")
                                                   : (a_shouldSave ? "Single.Save" : "Single.Discard"));
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto firstRoot = joined(fixture.root, "A");
    const auto secondRoot = joined(fixture.root, "B");
    CHECK(make_project(files, firstRoot, "Dirty A", "7f533c49-d416-47ea-98c1-026822b1e6ed", cue::tests::k_sceneText));
    CHECK(
        make_project(files, secondRoot, "Project B", "8f533c49-d416-47ea-98c1-026822b1e6ed", cue::tests::k_sceneText));
    const auto first = joined(firstRoot, "Project.cueproj");
    const auto second = joined(secondRoot, "Project.cueproj");
    const auto sceneFile = joined(firstRoot, "Content/Scenes/Start.cuescene");
    auto project = cue::Project::load(files, first);
    CHECK(project.has_value());
    auto probe = std::make_unique<cue::tests::FileSystemProbe>(files);
    auto *observedFiles = probe.get();
    auto config = host_config(fixture, a_useWorkers, a_graphics, std::move(probe));
    config.project = project.take_value();
    // Scene を明示しない Library 起動は、新規で未保存だが保存先が既知の Document を用意する
    cue::EditorHost host(std::move(config));
    CHECK(host.initialize().has_value());
    CHECK(host.project() && host.scene());
    const auto before = host.scene()->serialize();
    CHECK(before.has_value());
    const auto savedBefore = read(files, sceneFile);
    CHECK(!savedBefore.empty() && savedBefore != *before.try_value());

    CHECK(host.request_open_project(second).has_value() && host.has_pending_project_confirmation());
    CHECK(!host.can_open_project() && !host.request_open_project(first).has_value());
    CHECK(host.confirm_open_project(cue::ProjectOpenSaveChoice::Cancel).has_value());
    CHECK(!host.has_pending_project_confirmation() && host.project()->file().utf8() == first.utf8());
    CHECK(step_frames(host));
    CHECK(read(files, sceneFile) == savedBefore && host.project()->file().utf8() == first.utf8());

    if (a_shouldSave)
    {
        CHECK(host.request_open_project(second).has_value() && host.has_pending_project_confirmation());
        observedFiles->failSave = true;
        CHECK(!host.confirm_open_project(cue::ProjectOpenSaveChoice::Save).has_value());
        observedFiles->failSave = false;
        CHECK(!host.has_pending_project_confirmation());
        CHECK(host.project()->file().utf8() == first.utf8() && read(files, sceneFile) == savedBefore);
        CHECK(step_frames(host) && host.project()->file().utf8() == first.utf8());
    }
    // 同じ Project の保存付き再選択は、保存前の候補ではなく保存後の Scene を読み直す
    const auto &destination = a_shouldSave ? first : second;
    CHECK(host.request_open_project(destination).has_value() && host.has_pending_project_confirmation());
    CHECK(
        host.confirm_open_project(a_shouldSave ? cue::ProjectOpenSaveChoice::Save : cue::ProjectOpenSaveChoice::Discard)
            .has_value());
    CHECK(!host.has_pending_project_confirmation());
    CHECK(step_frames(host) && host.project()->file().utf8() == destination.utf8());
    CHECK(read(files, sceneFile) == (a_shouldSave ? *before.try_value() : savedBefore));
    if (a_shouldSave)
    {
        auto after = host.scene()->serialize();
        CHECK(after.has_value() && *after.try_value() == *before.try_value());
    }
    CHECK(a_graphics.shutdown(host).has_value());
    return 0;
}

/// @brief 外部 Checkout で未保存確認を取り消し、切替先を保存せずに読み込む
int test_git_checkout(SwitchGraphics &a_graphics, bool a_useWorkers)
{
    const cue::tests::TestPhase phase(a_useWorkers ? "Workers.Checkout" : "Single.Checkout");
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto root = joined(fixture.root, "Game");
    const auto metadata = joined(fixture.root, "GitMetadata");
    const auto head = joined(metadata, "HEAD");
    const auto lock = joined(metadata, "index.lock");
    const auto projectFile = joined(root, "Project.cueproj");
    const auto sceneFile = joined(root, "Content/Scenes/Start.cuescene");
    const auto replacement = render_scene("Branch B Scene");
    CHECK(make_project(files, root, "Branch A", "7f533c49-d416-47ea-98c1-026822b1e6ed", cue::tests::k_sceneText,
                       false, true));
    CHECK(files.create_directories(metadata).has_value());
    CHECK(write(files, joined(root, ".git"), "gitdir: ../GitMetadata\n"));
    CHECK(write(files, head, "ref: refs/heads/branch-a\n"));
    auto project = cue::Project::load(files, projectFile);
    CHECK(project.has_value());
    auto probe = std::make_unique<cue::tests::FileSystemProbe>(files);
    auto *observed = probe.get();
    auto config = host_config(fixture, a_useWorkers, a_graphics, std::move(probe));
    config.project = project.take_value();
    auto builder = std::make_unique<BuildFixture>();
    auto *observedBuild = builder.get();
    config.gameBuildService = std::move(builder);
    cue::EditorHost host(std::move(config));
    CHECK(host.initialize().has_value());
    CHECK(observedBuild->configureRequests == 1 && observedBuild->current.purpose == cue::GameBuildPurpose::IdeProject);
    observedBuild->current.state = cue::GameBuildState::Succeeded;
    const auto original = host.scene()->serialize();
    CHECK(original.has_value() && read(files, sceneFile) != *original.try_value());
    CHECK(host.request_open_project(projectFile).has_value() && host.has_pending_project_confirmation());
    observedBuild->current.state = cue::GameBuildState::Configuring;
    CHECK(write(files, lock, "checkout in progress"));
    CHECK(make_project(files, root, "Branch B", "7f533c49-d416-47ea-98c1-026822b1e6ed", replacement, false, true));
    CHECK(write(files, head, "ref: refs/heads/branch-b\n"));
    CHECK(!host.confirm_open_project(cue::ProjectOpenSaveChoice::Save).has_value());
    CHECK(read(files, sceneFile) == replacement);
    CHECK(host.scene()->descriptor().name != "Branch B Scene");
    CHECK(files.remove(lock).has_value());
    observed->failSave = true;
    CHECK(step_frames(host));
    CHECK(host.scene() && host.scene()->descriptor().name == "Branch B Scene");
    CHECK(host.project() && host.project()->descriptor().name == "Branch B");
    CHECK(observedBuild->cancellations == 1 && observedBuild->configureRequests == 2 &&
          observedBuild->current.state == cue::GameBuildState::Configuring);
    CHECK(!host.has_pending_project_confirmation() && read(files, sceneFile) == replacement);

    // 読み込めない切替先では旧 Scene を編集可能な状態に戻さない
    CHECK(write(files, head, "ref: refs/heads/branch-c\n"));
    CHECK(write(files, sceneFile, "invalid scene\n"));
    std::this_thread::sleep_for(std::chrono::milliseconds(260));
    CHECK(step_frames(host));
    CHECK(!host.scene() && host.can_open_project() && read(files, sceneFile) == "invalid scene\n");
    CHECK(a_graphics.shutdown(host).has_value());
    return 0;
}
} // namespace

/// @brief Single / Worker の両方で、同一 Editor Process の Project 再読込と保存境界を検証する
int main(int a_count, char **a_args)
{
    // 既定の WARP 検証を維持し、実 GPU の再検証ではソフトウェアへの代替を許さない
    CHECK(a_count == 1 || (a_count == 2 && std::string_view(a_args[1]) == "--hardware"));
    const auto adapter = a_count == 2 ? cue::dx12::AdapterSelection::HardwareOnly : cue::dx12::AdapterSelection::Warp;
    auto directory = cue::tests::warp_shader_cache_directory(adapter);
    CHECK(directory.has_value());
    SwitchGraphics graphics{adapter, directory.take_value()};
    for (const bool useWorkers : {false, true})
    {
        std::fprintf(stderr, "ProjectSwitch workers=%d switch\n", useWorkers);
        CHECK(test_switching(graphics, useWorkers) == 0);
        std::fprintf(stderr, "ProjectSwitch workers=%d save and discard\n", useWorkers);
        CHECK(test_dirty_document(graphics, useWorkers, true) == 0);
        CHECK(test_dirty_document(graphics, useWorkers, false) == 0);
        std::fprintf(stderr, "ProjectSwitch workers=%d checkout\n", useWorkers);
        CHECK(test_git_checkout(graphics, useWorkers) == 0);
    }
    // 時間は各操作の内数。再コンパイルと PSO 再生成を区別して記録する
    const auto &stats = graphics.totals;
    std::fprintf(stderr, "ProjectSwitch DXIL hits=%llu compiles=%llu PSO misses=%llu\n", stats.shaderDiskHits,
                 stats.shaderCompilations, stats.pipelineMisses);
    std::fprintf(stderr, "CueTestPhase ProjectSwitch.DXC %llu ms\n", stats.shaderCompileNanoseconds / 1000000ULL);
    return 0;
}

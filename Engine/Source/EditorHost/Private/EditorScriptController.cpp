#include "EditorScriptController.h"

#include <utility>

#include <EditorIde/ScriptSource.h>
#include <EditorUi/EditorLanguage.h>
#include <Platform/FileSystem.h>

namespace cue
{
namespace
{
/// @brief Metadata 専用子も含め、DLL の置換と重なる期間を判定する
bool play_is_busy(const PlayClient *a_play) noexcept
{
    if (!a_play)
        return false;
    const auto state = a_play->state();
    return state == PlayState::Describing || state == PlayState::Starting || state == PlayState::Running ||
           state == PlayState::Stopping || state == PlayState::WaitingForDebugger;
}
} // namespace

EditorScriptController::EditorScriptController(const Project &a_project, IFileSystem &a_files,
                                               IGameBuildService &a_build, IEditorIdeService &a_ide,
                                               EditorScriptCallbacks a_callbacks)
    : m_project(a_project), m_files(a_files), m_build(a_build), m_ide(a_ide), m_callbacks(std::move(a_callbacks)),
      m_owner(std::this_thread::get_id())
{
}

bool EditorScriptController::can_join_workspace() const noexcept
{
    const auto &build = m_build.status();
    return build.state == GameBuildState::Configuring && build.purpose == GameBuildPurpose::IdeProject &&
           build.workspaceDirectory.utf8() == m_project.ide_workspace().utf8();
}

Result<void> EditorScriptController::check_start(Request a_request) const
{
    if (std::this_thread::get_id() != m_owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorScript.owner"});
    const auto &build = m_build.status();
    const bool isIdeRequest = a_request == Request::OpenFolder || a_request == Request::OpenSource;
    const auto *play = m_callbacks.play ? m_callbacks.play() : nullptr;
    const bool canReload = a_request == Request::BuildScripts && play && play->state() == PlayState::Running &&
                           !play->is_debugging() && !play->is_reloading();
    if (m_status.isBusy || m_ide.status().state == IdeState::Running ||
        (build.state == GameBuildState::Configuring && !can_join_workspace()) ||
        build.state == GameBuildState::Building || build.isApplicationRunning ||
        (!isIdeRequest && !canReload && play_is_busy(play)))
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorScript.busy"});
    if (!m_project.descriptor().gameTarget)
        return Result<void>::failure({ErrorCategory::InvalidState, "EditorScript.no_game_target"});
    return Result<void>::success();
}

void EditorScriptController::transition(EditorScriptState a_state, const char *a_english, const char *a_japanese,
                                        bool a_busy)
{
    m_status.state = a_state;
    m_status.message = a_english;
    m_statusJapanese = a_japanese;
    m_status.isBusy = a_busy;
}

Result<void> EditorScriptController::start(Request a_request)
{
    auto access = check_start(a_request);
    if (!access.has_value())
        return access;
    auto target = current_native_game_build_target();
    if (!target.has_value())
        return Result<void>::failure(*target.try_error());
    if (m_callbacks.configuration)
        target.try_value()->configuration = m_callbacks.configuration();
    auto valid = validate_game_build_target(*target.try_value());
    if (!valid.has_value())
        return valid;
    const auto purpose = a_request == Request::OpenSource || a_request == Request::OpenFolder
                             ? GameBuildPurpose::IdeProject
                             : GameBuildPurpose::ScriptModule;
    const bool isJoining = can_join_workspace();
    if (!isJoining)
    {
        // 再利用の可否は Build Service が CMake の実際の生成物から判定する
        auto started = m_build.start(m_project, *target.try_value(), purpose);
        if (!started.has_value())
        {
            return started;
        }
    }
    m_ownsBuild = true;
    if (purpose == GameBuildPurpose::ScriptModule)
    {
        // 手動要求と自動要求を統合し、進行中の再編集だけを次の Build に残す
        observe_inputs(false);
        m_pendingBuild = false;
        m_diagnostics.clear();
        if (m_callbacks.invalidate)
            m_callbacks.invalidate();
    }
    m_request = a_request;
    m_reloadSession = 0;
    m_status.error.reset();
    m_status.processId = 0;
    if (isJoining && purpose == GameBuildPurpose::ScriptModule)
    {
        m_queuedBuildTarget = target.take_value();
    }
    if (isJoining || purpose == GameBuildPurpose::IdeProject)
    {
        transition(EditorScriptState::PreparingWorkspace, "Preparing Visual Studio workspace",
                   "Visual Studio のワークスペースを準備中", true);
    }
    else
    {
        transition(EditorScriptState::BuildingScripts, "Building game DLL", "ゲーム DLL をビルド中", true);
    }
    return Result<void>::success();
}

Result<void> EditorScriptController::open_folder()
{
    return start(Request::OpenFolder);
}

Result<void> EditorScriptController::open_script(std::string_view a_typeId, std::uint32_t a_line)
{
    auto access = check_start(Request::OpenSource);
    if (!access.has_value())
        return access;
    if (a_line == 0 || a_line > 0x7fffffffU)
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EditorScript.source_line"});
    auto source = resolve_script_source(m_files, m_project, a_typeId);
    if (!source.has_value())
        return Result<void>::failure(*source.try_error());
    m_source = source.take_value();
    m_sourceLine = a_line;
    return start(Request::OpenSource);
}

void EditorScriptController::observe_inputs(bool a_requiresBuild)
{
    if (std::this_thread::get_id() != m_owner || !m_project.descriptor().gameTarget)
        return;
    auto inputs = game_script_inputs(m_files, m_project);
    if (!inputs.has_value())
    {
        // 保存途中の欠落では Build しない。復旧した入力は同じ内容でも再照合する
        if (m_observedInputs)
        {
            m_observedInputs.reset();
            m_diagnostics.clear();
            if (m_callbacks.invalidate)
                m_callbacks.invalidate();
        }
        m_pendingBuild = false;
        return;
    }
    const auto configuration = m_callbacks.configuration ? m_callbacks.configuration() : GameBuildConfiguration::Debug;
    const bool changed = m_observedInputs && *m_observedInputs != *inputs.try_value();
    if (m_observedInputs && !changed && configuration == m_observedConfiguration)
        return;
    m_diagnostics.clear();
    m_pendingBuild = a_requiresBuild || changed;
    if (changed && m_callbacks.invalidate)
        m_callbacks.invalidate();
    m_observedInputs = inputs.take_value();
    m_observedConfiguration = configuration;
}

Result<void> EditorScriptController::build_if_changed()
{
    if (std::this_thread::get_id() != m_owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorScript.owner"});
    if (!m_pendingBuild || m_build.is_analyzing_assets() || !check_start(Request::BuildScripts).has_value())
        return Result<void>::success();
    m_pendingBuild = false;
    return build_scripts();
}

std::span<const GameScriptDiagnostic> EditorScriptController::diagnostics() const noexcept
{
    return m_diagnostics;
}

Result<void> EditorScriptController::build_scripts()
{
    return start(Request::BuildScripts);
}

Result<void> EditorScriptController::debug_play(const Scene &a_scene)
{
    auto access = check_start(Request::DebugPlay);
    if (!access.has_value())
        return access;
    // UI / Document の借用を Build 中へ持ち越さない
    m_scene = a_scene;
    auto started = start(Request::DebugPlay);
    if (!started.has_value())
        m_scene.reset();
    return started;
}

void EditorScriptController::on_play_started() noexcept
{
    // 通常 Play は IDE 要求を発行しない。別の Build や IDE 操作の結果はそのまま保持する
    if (std::this_thread::get_id() == m_owner && m_request == Request::DebugPlay &&
        m_status.state == EditorScriptState::Failed)
    {
        m_status = {};
        m_statusJapanese = "";
    }
}

Result<void> EditorScriptController::fail(Error a_error)
{
    auto cancelled = cancel();
    (void)cancelled;
    a_error.category = ErrorCategory::PlatformFailure;
    m_status.error = a_error;
    transition(EditorScriptState::Failed, "Script / IDE operation failed", "スクリプトまたは IDE の操作に失敗しました",
               false);
    m_workspace = {};
    return Result<void>::failure(std::move(a_error));
}

Result<void> EditorScriptController::cancel()
{
    if (std::this_thread::get_id() != m_owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorScript.owner"});
    std::optional<Error> failure;
    auto ide = m_ide.cancel();
    if (!ide.has_value())
        failure = *ide.try_error();
    if (m_ownsBuild)
    {
        auto stopped = m_build.cancel();
        if (!stopped.has_value() && !failure)
            failure = *stopped.try_error();
    }
    auto *play = m_callbacks.play ? m_callbacks.play() : nullptr;
    if (m_request == Request::DebugPlay && m_hasDebugSession && play && play->is_debugging() &&
        play->session_id() == m_debugSessionId)
    {
        auto stopped = play->stop();
        if (!stopped.has_value() && !failure)
            failure = *stopped.try_error();
    }
    m_ownsBuild = false;
    m_queuedBuildTarget.reset();
    if (m_request == Request::DebugPlay)
    {
        m_hasDebugSession = false;
        m_debugSessionId = 0;
    }
    m_scene.reset();
    transition(EditorScriptState::Cancelled, "Script / IDE operation cancelled",
               "スクリプトまたは IDE の操作を中止しました", false);
    return failure ? Result<void>::failure(*failure) : Result<void>::success();
}

Result<void> EditorScriptController::start_debug_child()
{
    if (!m_scene || !m_callbacks.startDebug)
        return fail({ErrorCategory::InvalidState, "EditorScript.debug_scene"});
    auto started = m_callbacks.startDebug(*m_scene);
    if (!started.has_value())
        return fail(*started.try_error());
    m_hasDebugSession = true;
    auto *play = m_callbacks.play ? m_callbacks.play() : nullptr;
    m_debugSessionId = play ? play->session_id() : 0;
    m_scene.reset();
    transition(EditorScriptState::StartingDebug, "Waiting for Play debugger gate",
               "再生プロセスのデバッガー待機を確認中", true);
    return Result<void>::success();
}

Result<void> EditorScriptController::poll()
{
    if (std::this_thread::get_id() != m_owner)
        return Result<void>::failure({ErrorCategory::WrongThread, "EditorScript.owner"});
    // IDE 操作を挟んでも、古い Debug Session の所有権を次の通常 Play へ持ち越さない
    if (m_hasDebugSession)
    {
        const auto *play = m_callbacks.play ? m_callbacks.play() : nullptr;
        const bool isSameSession = play && play->is_debugging() && play->session_id() == m_debugSessionId;
        const bool isStopped =
            isSameSession && (play->state() == PlayState::Stopped || play->state() == PlayState::Failed);
        if (!isSameSession || isStopped)
        {
            m_hasDebugSession = false;
            m_debugSessionId = 0;
            if (isSameSession && play->state() == PlayState::Failed && m_request == Request::DebugPlay)
                return fail({ErrorCategory::PlatformFailure, std::string(play->error())});
            if (m_status.isBusy && m_request == Request::DebugPlay)
                return fail({ErrorCategory::PlatformFailure, "EditorScript.debug_session_ended"});
            if (m_status.state == EditorScriptState::Debugging)
                transition(EditorScriptState::Succeeded, "Debug Play stopped", "デバッグ再生を停止しました", false);
        }
    }
    auto ide = m_ide.poll();
    if (!ide.has_value() && m_status.isBusy)
        return fail(*ide.try_error());
    if (!m_status.isBusy && m_status.state != EditorScriptState::Debugging)
        return Result<void>::success();
    if (m_status.state == EditorScriptState::PreparingWorkspace || m_status.state == EditorScriptState::BuildingScripts)
    {
        const auto &build = m_build.status();
        if (build.state == GameBuildState::Failed)
        {
            if (m_request == Request::BuildScripts || m_request == Request::DebugPlay)
                m_diagnostics = game_script_diagnostics(m_files, m_project, build.log);
            return fail(build.error.value_or(Error{ErrorCategory::PlatformFailure, "EditorScript.build_failed"}));
        }
        if (build.state == GameBuildState::Cancelled)
            return cancel();
        if (build.state != GameBuildState::Succeeded)
            return Result<void>::success();
        m_ownsBuild = false;
        m_workspace = build.workspaceDirectory;
        if (m_workspace.is_empty() || m_workspace.utf8() != m_project.ide_workspace().utf8())
            return fail({ErrorCategory::InvalidState, "EditorScript.workspace_mismatch"});
        if (m_queuedBuildTarget)
        {
            // Configure と DLL Build を同じ Project の排他で直列化する
            auto started = m_build.start(m_project, *m_queuedBuildTarget, GameBuildPurpose::ScriptModule);
            m_queuedBuildTarget.reset();
            if (!started.has_value())
            {
                return fail(*started.try_error());
            }
            m_ownsBuild = true;
            transition(EditorScriptState::BuildingScripts, "Building game DLL", "ゲーム DLL をビルド中", true);
            return Result<void>::success();
        }
        if (m_request == Request::DebugPlay)
            return start_debug_child();
        if (m_request == Request::BuildScripts)
        {
            auto refreshed = m_callbacks.reload
                                 ? m_callbacks.reload()
                                 : Result<void>::failure({ErrorCategory::InvalidState, "EditorScript.reload"});
            if (!refreshed.has_value())
                return fail(*refreshed.try_error());
            const auto *play = m_callbacks.play ? m_callbacks.play() : nullptr;
            if (play && play->is_reloading())
                m_reloadSession = play->session_id();
            transition(EditorScriptState::ReloadingScripts, "Reloading script types", "スクリプト型を再読み込み中",
                       true);
            return Result<void>::success();
        }
        auto opened = m_request == Request::OpenSource ? m_ide.open_source(m_workspace, m_source, m_sourceLine)
                                                       : m_ide.open_folder(m_workspace);
        if (!opened.has_value())
            return fail(*opened.try_error());
        transition(EditorScriptState::OpeningIde, "Opening Visual Studio", "Visual Studio を起動中", true);
    }
    else if (m_status.state == EditorScriptState::OpeningIde || m_status.state == EditorScriptState::AttachingDebugger)
    {
        const auto &status = m_ide.status();
        if (status.state == IdeState::Failed)
            return fail(status.error.value_or(Error{ErrorCategory::PlatformFailure, "EditorScript.ide_failed"}));
        if (status.state == IdeState::Cancelled)
            return cancel();
        if (status.state != IdeState::Succeeded)
            return Result<void>::success();
        if (m_status.state == EditorScriptState::OpeningIde)
            transition(EditorScriptState::Succeeded, "Visual Studio ready", "Visual Studio の準備が完了しました",
                       false);
        else
        {
            auto *play = m_callbacks.play ? m_callbacks.play() : nullptr;
            if (!play || play->process_id() != m_status.processId)
                return fail({ErrorCategory::InvalidState, "EditorScript.debug_process_changed"});
            auto continued = play->continue_debug();
            if (!continued.has_value())
                return fail(*continued.try_error());
            transition(EditorScriptState::StartingDebug, "Starting script under debugger",
                       "デバッガー付きでスクリプトを起動中", true);
        }
    }
    else
    {
        auto *play = m_callbacks.play ? m_callbacks.play() : nullptr;
        if (!play || play->state() == PlayState::Failed)
            return fail(
                {ErrorCategory::PlatformFailure, play ? std::string(play->error()) : "EditorScript.play_missing"});
        if (m_status.state == EditorScriptState::ReloadingScripts && m_reloadSession)
        {
            if (play->session_id() != m_reloadSession || play->state() != PlayState::Running)
                return fail({ErrorCategory::InvalidState, "EditorScript.reload_interrupted"});
            if (play->is_reloading())
                return Result<void>::success();
            if (!play->reload_error().empty())
                return fail({ErrorCategory::InvalidState, std::string(play->reload_error())});
            if (m_callbacks.onHotReload)
                m_callbacks.onHotReload();
            transition(EditorScriptState::Succeeded, "Scripts reloaded during Play", "再生中にスクリプトを更新しました",
                       false);
        }
        else if (m_status.state == EditorScriptState::ReloadingScripts && play->state() == PlayState::Stopped)
            transition(EditorScriptState::Succeeded, "Game DLL built and script types reloaded",
                       "ゲーム DLL のビルドとスクリプト型の再読み込みが完了しました", false);
        else if (play->state() == PlayState::WaitingForDebugger && m_status.state == EditorScriptState::StartingDebug)
        {
            m_status.processId = play->process_id();
            auto attached = m_ide.attach_debugger(m_workspace, m_status.processId, m_callbacks.playExecutable);
            if (!attached.has_value())
                return fail(*attached.try_error());
            transition(EditorScriptState::AttachingDebugger, "Attaching Visual Studio debugger",
                       "Visual Studio のデバッガーを接続中", true);
        }
        else if (m_hasDebugSession && play->state() == PlayState::Running)
            transition(EditorScriptState::Debugging, "Debug Play running", "デバッグ再生中", false);
        else if (m_hasDebugSession && play->state() == PlayState::Stopped)
        {
            m_hasDebugSession = false;
            transition(EditorScriptState::Succeeded, "Debug Play stopped", "デバッグ再生を停止しました", false);
        }
    }
    return Result<void>::success();
}

const EditorScriptStatus &EditorScriptController::status() const noexcept
{
    return m_status;
}
std::string_view EditorScriptController::status_message(EditorLanguage a_language) const noexcept
{
    return editor_text(a_language, m_status.message.c_str(), m_statusJapanese);
}
} // namespace cue

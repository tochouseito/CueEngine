#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Path.h>
#include <ProjectBuild/BuildTarget.h>

namespace cue
{
class IFileSystem;
class Project;

/// @brief 登録済みの C# へ戻れる診断。ログの Path を IDE に直接渡さない
struct GameScriptDiagnostic final
{
    std::string typeId;
    std::uint32_t line = 0;
    std::string message;
};

/// @brief 登録表と全登録済み C# を成果物検証と同じ順序で読み、内容の変更を識別する
[[nodiscard]] Result<std::string> game_script_inputs(IFileSystem &a_files, const Project &a_project);
/// @brief Roslyn と CueRuntime の失敗ログから登録表と一致する位置だけを抽出する
[[nodiscard]] std::vector<GameScriptDiagnostic> game_script_diagnostics(IFileSystem &a_files, const Project &a_project,
                                                                        std::string_view a_log);

/// @brief 検証時点で完成したゲーム成果物の所有 Path。DLL 自体は読み込まず、後の変更は保証しない
struct GameBuildArtifacts final
{
    Path directory;
    Path manifestFile;
    Path moduleFile;
    Path staticLibraryFile;
    std::string gameTarget;
    GameBuildConfiguration configuration = GameBuildConfiguration::Debug;
    GameBuildTarget buildTarget;
};

/// @brief 明示選択した対象から Project の Build/<Platform>/<Architecture>/<Configuration> を解決する
/// File の作成は行わない。未指定 / 未対応と gameTarget のない Project を拒否し、別対象へ戻らない
[[nodiscard]] Result<Path> game_build_directory(const Project &a_project, const GameBuildTarget &a_target);
/// @brief Native の Editor / Play 用の互換入口。製品 Build は明示対象の Overload を使う
[[nodiscard]] Result<Path> game_build_directory(const Project &a_project, GameBuildConfiguration a_configuration);
/// @brief 未ビルドで Manifest がない場合だけを判定する。公開済みの DLL やライブラリの欠落は含まない
[[nodiscard]] bool is_game_build_manifest_missing(const Error &a_error) noexcept;
/// @brief 旧 Manifest や登録表 / C# との不一致を再 Build の案内対象として判別する
[[nodiscard]] bool is_game_script_build_required(const Error &a_error) noexcept;
/// @brief Manifest の Project / Target / 構成 / ABI と成果物・登録表・登録済み C# の SHA-256 を検証する
/// FileSystem を呼出中だけ借りる。同期の読込は起動 / Reload / Play 前に行い、毎 Frame は呼ばない
/// 存在確認後の変更を防ぐ Lock は持たない。実行時も子 Process 内で DLL の ABI を再検証する
[[nodiscard]] Result<GameBuildArtifacts> load_game_build_artifacts(IFileSystem &a_files, const Project &a_project,
                                                                   const GameBuildTarget &a_target);
/// @brief Native の Editor / Play 用の互換入口。成果物の現在構成も呼出側が明示する
[[nodiscard]] Result<GameBuildArtifacts> load_game_build_artifacts(IFileSystem &a_files, const Project &a_project,
                                                                   GameBuildConfiguration a_configuration);
} // namespace cue

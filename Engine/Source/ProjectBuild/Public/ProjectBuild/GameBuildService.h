#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <ProjectBuild/AssetPackage.h>
#include <ProjectBuild/BuildTarget.h>
#include <ProjectBuild/GameAppSettings.h>

namespace cue
{
class Project;

/// @brief 収録予定の確認と、確認した ID に対する設定変更を区別する
struct PackageInclusionChange final
{
    std::string assetId;
    bool includeInPackage = false;
};

/// @brief 製品のビルド進行と独立した、保存済み Content の解析結果
struct AssetPlanStatus final
{
    std::optional<AssetPackagePlan> plan;
    std::string error;
    std::uint64_t revision = 0;
    bool isBusy = false;
};

/// @brief 一つの製品 Build 要求の進行。成功は Package の再検証完了を含む
enum class GameBuildState
{
    Idle,
    Configuring,
    Building,
    Succeeded,
    Failed,
    Cancelled
};

/// @brief ゲームを Root とする生成対象。IDE と Script は開発 Tree、製品は専用 Tree を使う
enum class GameBuildPurpose
{
    App,
    ScriptModule,
    IdeProject
};

/// @brief Editor が表示する現在値。Status の借用は次の Service 操作まで有効
struct GameBuildStatus final
{
    GameBuildState state = GameBuildState::Idle;
    GameBuildTarget target;
    std::optional<Error> error;
    std::optional<std::uint32_t> exitCode;
    Path outputDirectory;
    Path executable;
    // 標準出力と標準 Error の末尾を上限付きで保持し、毎 Frame の File 出力は行わない
    std::string log;
    bool isLogTruncated = false;
    bool isApplicationRunning = false;
    std::optional<std::uint32_t> applicationExitCode;
    GameBuildPurpose purpose = GameBuildPurpose::App;
    // IdeProject では Configure 中から対象 Root を返し、同じ Project の IDE 要求を合流できるようにする
    Path workspaceDirectory;
    Path moduleFile;
    Path symbolsFile;
    GameAppSettings appSettings;
};

/// @brief Build と製品起動を抽象化する。全操作・破棄は生成 Thread で直列化し、再入しない
/// Project / Target の借用は start 中だけ。Build 子孫は shutdown で停止し、製品の独立実行は停止しない
class IGameBuildService
{
  public:
    /// @brief Platform 実装の一意所有を許可する
    IGameBuildService() = default;
    /// @brief Build 子孫を回収し、製品 Process の監視 Handle だけを解放する
    virtual ~IGameBuildService() = default;
    IGameBuildService(const IGameBuildService &) = delete;
    IGameBuildService &operator=(const IGameBuildService &) = delete;
    /// @brief 指定時は明示収録を保存してから、製品を出力せずに収録予定を非同期で再計算する
    [[nodiscard]] virtual Result<void> refresh_asset_plan(
        const Project &a_project, const std::optional<PackageInclusionChange> &a_change = std::nullopt)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GameBuild.asset_plan_unsupported"});
    }
    /// @brief 解析未対応なら nullptr。結果の借用期間は次の Service 操作まで
    [[nodiscard]] virtual const AssetPlanStatus *asset_plan_status() const noexcept
    {
        return nullptr;
    }
    /// @brief 通常のビルドと同じ排他を保持している間だけ true を返す
    [[nodiscard]] bool is_analyzing_assets() const noexcept
    {
        const auto *analysis = asset_plan_status();
        return analysis && analysis->isBusy;
    }
    /// @brief 入力を検証し非待機で開始する。二重実行・製品稼働中は拒否し、検証失敗では旧結果を維持する
    [[nodiscard]] virtual Result<void> start(const Project &a_project, const GameBuildTarget &a_target) = 0;
    /// @brief IDE 生成・開発 DLL Build を明示する。旧実装は製品だけを受け付ける互換入口
    [[nodiscard]] virtual Result<void> start(const Project &a_project, const GameBuildTarget &a_target,
                                             GameBuildPurpose a_purpose)
    {
        if (a_purpose != GameBuildPurpose::App)
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GameBuild.purpose_unsupported"});
        return start(a_project, a_target);
    }
    /// @brief 上限付き出力と終了を非待機で回収し、Configure 成功後だけ Build を開始する
    [[nodiscard]] virtual Result<void> poll() = 0;
    /// @brief Build 子孫へ取消を要求する。完了済みなら何も変更せず成功する
    [[nodiscard]] virtual Result<void> cancel() = 0;
    /// @brief 最後に成功した配布物を再検証し、製品 Process を独立起動する。終了は poll で回収する
    [[nodiscard]] virtual Result<void> launch() = 0;
    /// @brief Owner Thread で旧 Project の要求・成功成果物・表示値を破棄し、次の start を許可する
    /// Build / 製品の実行中と停止後は拒否し、失敗時は旧状態を維持する。Status の借用は成功時に失効する
    [[nodiscard]] virtual Result<void> reset_project()
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "GameBuild.reset_project_unsupported"});
    }
    /// @brief Build 子孫を停止して Service を閉じる。複数回呼べ、製品は終了させない
    [[nodiscard]] virtual Result<void> shutdown() = 0;
    /// @brief Owner Thread が現在の表示値を借用する。Thread-safe な Snapshot ではない
    [[nodiscard]] virtual const GameBuildStatus &status() const noexcept = 0;
};
} // namespace cue

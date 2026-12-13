#pragma once

#include <cstdint>
#include <optional>

#include <Foundation/Path.h>
#include <RenderData/RenderScene.h>

namespace cue
{
class IFileSystem;

/// @brief 起動時だけ受け取る製品検証用の明示設定。通常起動では無制限・Hardware 描画
struct AppValidationOptions final
{
    std::uint64_t maxFrames = 0;
    bool isWarp = false;
    bool isValidateOnly = false;
    std::optional<Path> report;
    std::optional<Path> pipelineCacheDirectory;
    bool isRequested = false;
};

/// @brief 計測中は所有値だけを保持し、終了後に一度だけ書き出す
struct AppValidationMetrics final
{
    std::uint64_t completedSimulationTicks = 0;
    std::uint64_t completedRenders = 0;
    std::uint64_t textureOverrideFrames = 0;
    std::uint64_t textureBudgetRejections = 0;
    std::uint32_t startupTextureTableSlots = 0;
    std::uint32_t startupResidentTextureCount = 0;
    std::uint64_t startupResidentTextureBytes = 0;
    std::uint32_t peakResidentTextureCount = 0;
    std::uint64_t peakResidentTextureBytes = 0;
    std::uint32_t finalResidentTextureCount = 0;
    std::uint64_t reclaimedMeshRanges = 0;
    std::uint64_t meshCount = 0;
    std::uint64_t peakMeshCount = 0;
    std::uint64_t startupPsoMemoryHits = 0;
    std::uint64_t startupPsoCreations = 0;
    std::uint64_t startupPsoDiskHits = 0;
    std::uint64_t startupPsoDiskMisses = 0;
    std::uint64_t startupPsoDiskRejected = 0;
    std::uint64_t startupPsoDiskLoadFailures = 0;
    std::uint64_t startupPsoDiskSaveFailures = 0;
    std::uint64_t startupPsoCreationNanoseconds = 0;
    std::uint64_t hostInitializationNanoseconds = 0;
    bool hasCamera = false;
    bool isStaticRegistration = false;
    bool hasNormalShutdown = false;
    std::optional<math::float4x4> initialWorld;
    std::optional<math::float4x4> finalWorld;
};

/// @brief Windows 標準の引数分割で、重複・未知・範囲外を拒否して所有値へ変換する
[[nodiscard]] Result<AppValidationOptions> read_app_validation_options();
/// @brief 描画前の Snapshot を借り、最初と最後の Mesh 行列を値として記録する
void observe_app_snapshot(AppValidationMetrics &a_metrics, const SceneRenderSnapshot &a_snapshot);
/// @brief 明示された検証先にだけ、一度の原子的保存を行う。未指定時は何も出力しない
[[nodiscard]] Result<void> write_app_validation_report(IFileSystem &a_files,
                                                          const AppValidationOptions &a_options,
                                                          const AppValidationMetrics &a_metrics);
} // namespace cue

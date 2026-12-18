#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <Foundation/Path.h>
#include <RenderData/RenderScene.h>

namespace cue
{
class FrameGraph;
class IFileSystem;
class IRenderDevice;
class WindowsHost;
namespace dx12
{
class DX12GpuResource;
}

/// @brief 起動時だけ受け取る製品検証用の明示設定。通常起動では無制限・Hardware 描画
struct AppValidationOptions final
{
    std::uint64_t maxFrames = 0;
    bool isWarp = false;
    bool isValidateOnly = false;
    bool measuresGpu = false;
    std::optional<Path> report;
    std::optional<Path> image;
    std::optional<Path> pipelineCacheDirectory;
    bool isRequested = false;
};

/// @brief 完了済み Frame の Timestamp と、その回収時点の Process の Local VRAM を組にする
struct AppValidationGpuSample final
{
    std::uint64_t frame = 0;
    std::int64_t meshNanoseconds = 0;
    std::int64_t clusterLightsNanoseconds = 0;
    std::int64_t deferredLightingNanoseconds = 0;
    std::int64_t graphicsPassNanoseconds = 0;
    std::uint64_t localVideoMemoryBytes = 0;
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
    std::string adapterName;
    std::vector<AppValidationGpuSample> gpuSamples;
};

/// @brief Graph の停止で GPU 完了を確認するまで撮影対象の Readback を保つ
struct AppValidationImage final
{
    /// @brief 撮影が要求された Frame でのみ Readback を生成する
    AppValidationImage();
    /// @brief Capture Pass と GPU の停止後に残った Readback を破棄する
    ~AppValidationImage();

    std::unique_ptr<dx12::DX12GpuResource> readback;
    std::uint64_t byteSize = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t rowPitch = 0;
    bool isBgra = false;
    bool shouldCopy = false;
};

/// @brief Windows 標準の引数分割で、重複・未知・範囲外を拒否して所有値へ変換する
[[nodiscard]] Result<AppValidationOptions> read_app_validation_options();
/// @brief 描画前の Snapshot を借り、最初と最後の Mesh 行列を値として記録する
void observe_app_snapshot(AppValidationMetrics &a_metrics, const SceneRenderSnapshot &a_snapshot);
/// @brief Owner Thread で最後に回収された Frame を一度だけ測定する
[[nodiscard]] Result<void> sample_app_gpu(AppValidationMetrics &a_metrics, const WindowsHost &a_host,
                                          const IRenderDevice &a_device);
/// @brief FinalColor を一度だけ Readback へコピーする検証 Pass を Graph へ追加する
[[nodiscard]] Result<void> add_app_validation_capture(FrameGraph &a_graph, AppValidationImage &a_image);
/// @brief Fence 完了後に画像を PPM として原子的に保存し、成功・失敗を問わず Readback を解放する
[[nodiscard]] Result<void> write_app_validation_image(IFileSystem &a_files, const Path &a_path,
                                                       AppValidationImage &a_image);
/// @brief 明示された検証先にだけ、一度の原子的保存を行う。未指定時は何も出力しない
[[nodiscard]] Result<void> write_app_validation_report(IFileSystem &a_files,
                                                          const AppValidationOptions &a_options,
                                                          const AppValidationMetrics &a_metrics);
} // namespace cue

#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <Profiler/TimingSamples.h>
#include <RHI/Presentation.h>
#include <RHI/Queue.h>

namespace cue
{
/// @brief 同じ GPU Pass で得た件数。未接続時と非対応の Shader 段階は -1 として区別する
struct GpuPipelineStatistics final
{
    std::int64_t inputVertices = -1;
    std::int64_t inputPrimitives = -1;
    std::int64_t vertexInvocations = -1;
    std::int64_t pixelInvocations = -1;
    std::int64_t computeInvocations = -1;
    std::int64_t amplificationInvocations = -1;
    std::int64_t meshInvocations = -1;
    std::int64_t meshPrimitives = -1;
    std::int64_t candidateInstances = -1;
    std::int64_t submittedInstances = -1;
    std::int64_t submittedMeshlets = -1;
    std::int64_t submittedTriangles = -1;
    // AS の最終判定を通った Meshlet 数。MS のスレッド起動数や出力三角形数とは独立
    std::int64_t outputMeshlets = -1;
};

/// @brief GPU 完了後に確定した Pass の経過時間。未対応 Queue は未計測として保持する
struct GpuPassTiming final
{
    std::string name;
    QueueType queue = QueueType::Graphics;
    std::chrono::nanoseconds duration{};
    // GPU 完了後に有効な Timestamp が回収できたか
    bool isAvailable = false;
    TimingStatistics statistics;
    GpuPipelineStatistics pipeline;
};

/// @brief Graph の CPU 時間と完了済み GPU Pass 時間を所有 Snapshot として返す
struct MainFrameGraphPerformance final
{
    // CPU が Graph の Command を記録した時間
    TimingStatistics record;
    // 同じ GPU 資源枠を再利用するまでの待機時間
    TimingStatistics frameWait;
    TimingStatistics present;
    std::vector<GpuPassTiming> gpuPasses;
    // GPU 完了と計測結果の回収が済んだ Frame の累計
    std::uint64_t completedGpuFrames = 0;
    // GPU 未完了 Frame 上限による待機時間
    TimingStatistics gpuQueueWait;
    // Waitable の表示準備待機時間
    TimingStatistics presentationReadyWait;
    TimingStatistics presentInterval;
    TimingStatistics displayInterval;
    // 観測した未完了 GPU Frame 数の最大値
    std::uint32_t peakUnfinishedGpuFrames = 0;
    std::uint32_t unfinishedGpuFrames = 0;
    PresentationTiming presentation;
    // Present API 本体の開始から復帰までの時間
    TimingStatistics presentApi;
    // Present 復帰後に表示統計を取得した時間
    TimingStatistics presentationStatistics;
    // Main が Frame 採用の準備確認に使った全時間
    TimingStatistics admissionWait;
    TimingStatistics mainGpuWait;
    TimingStatistics mainPresentationWait;
    TimingStatistics mainResourceWait;
    // 上の確認単位の時間に対応する待機発生時だけの系列。totalSampleCount は累積の発生回数
    TimingStatistics gpuQueueBlocked;
    TimingStatistics presentationReadyBlocked;
    TimingStatistics frameBlocked;
    TimingStatistics mainGpuBlocked;
    TimingStatistics mainPresentationBlocked;
    TimingStatistics mainResourceBlocked;
};
} // namespace cue

#pragma once

#include <chrono>
#include <cstdint>

#include <WindowsHost/WindowsHost.h>

namespace cue
{
/// @brief Play と製品 App で共通の固定更新。描画 FPS と独立して運用する
inline constexpr std::uint32_t k_gameSimulationHz = 60;
inline constexpr auto k_gameSimulationStep =
    std::chrono::round<std::chrono::nanoseconds>(std::chrono::duration<double>(1.0 / k_gameSimulationHz));

/// @brief World の所有 Thread を移譲せず、更新から表示まで同じ Thread で直列に進める
[[nodiscard]] inline FrameControllerDesc game_frame_desc(std::uint32_t a_maxFps)
{
    return {.maxFramesInFlight = 1, .useWorkerThreads = false, .maxFps = a_maxFps};
}

/// @brief CPU と GPU の枠数を合わせ、描画上限とは別に固定 Tick と専用 Worker 予約を設定する
inline void configure_game_frames(WindowsHostConfig &a_config, std::uint32_t a_maxFps, std::uint32_t a_reservedWorkers)
{
    a_config.frame = game_frame_desc(a_maxFps);
    a_config.performancePolicy.maxFps = 10000;
    a_config.gpu.resourceFrameCount = a_config.frame.maxFramesInFlight;
    a_config.gpu.maxFramesInFlight = a_config.frame.maxFramesInFlight;
    a_config.simulation.frequencyHz = k_gameSimulationHz;
    a_config.reservedWorkerCount = a_reservedWorkers;
}
} // namespace cue

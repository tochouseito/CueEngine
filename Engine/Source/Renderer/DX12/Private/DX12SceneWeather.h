#pragma once

#include "DX12SceneHistory.h"

#include <cstdint>
#include <functional>

#include <FrameGraph/FrameGraph.h>
#include <RenderData/RenderScene.h>

namespace cue::dx12
{
/// @brief シャドウアトラス内の降雨専用タイル。辺長ゼロなら屋根なし
struct RainProjection final
{
    math::float4x4 projection{};
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t size = 0;
};

/// @brief 記録中だけ公開フレームのカメラとライトを借りる
struct WeatherFrame final
{
    const RenderCameraData *camera = nullptr;
    const SceneRenderSnapshot *scene = nullptr;
    ScenePostProcess settings{};
    SceneViewSample sample{};
    RainProjection rain{};
    double seconds = 0;
    std::uint64_t number = 0;
    bool reset = false;
};

/// @brief 雨粒と屋根の投影に同じ速度を使う
[[nodiscard]] math::float3 rain_direction(const SceneWeather &a_weather) noexcept;

/// @brief 高度に応じて太陽または月の光線を返す
[[nodiscard]] RenderDirectionalLight celestial_light(const ScenePostProcess &a_settings) noexcept;

/// @brief 各 View の HDR 合成前に登録し、記録後は借用した Snapshot を保持しない
[[nodiscard]] Result<void> add_scene_weather(FrameGraph &a_graph, bool a_secondary,
                                             std::function<WeatherFrame(std::uint32_t)> a_read);
} // namespace cue::dx12

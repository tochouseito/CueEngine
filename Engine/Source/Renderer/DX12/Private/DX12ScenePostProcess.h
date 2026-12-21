#pragma once

#include "DX12SceneHistory.h"

#include <array>
#include <cstdint>
#include <functional>

#include <FrameGraph/FrameGraph.h>
#include <Math/Matrix4x4.h>
#include <Math/Vector2.h>
#include <RenderData/RenderScene.h>
#include <RenderData/SceneDisplay.h>

namespace cue::dx12
{
/// @brief 8 位相を対称に配置し、静止中の平均投影を元の画素中心に一致させる
[[nodiscard]] inline math::float2 scene_jitter(std::uint64_t a_frame, std::uint32_t a_width, std::uint32_t a_height)
{
    constexpr std::array<math::float2, 8> k_offsets = {{
        {-3, 1}, {5, -5}, {-7, -3}, {1, 7}, {3, -1}, {-5, 5}, {7, 3}, {-1, -7}}};
    const auto &offset = k_offsets[a_frame % k_offsets.size()];
    return {offset.x / (8.0f * float(a_width)), offset.y / (8.0f * float(a_height))};
}

/// @brief 正の奥行きが -View.z になる射影へ NDC のずれを加える
inline void jitter_projection(math::float4x4 &a_projection, math::float2 a_offset)
{
    a_projection.values[2][0] -= a_offset.x;
    a_projection.values[2][1] -= a_offset.y;
}

/// @brief View ごとに GPU へ固定する入力。Camera は記録中の公開 Frame から借用する
struct ScenePostFrame final
{
    const RenderCameraData *camera = nullptr;
    ScenePostProcess options;
    SceneDisplay display = SceneDisplay::Lit;
    std::uint64_t number = 0;
    double seconds = 0.0;
    bool isVisible = false;
    bool vignette = false;
    SceneViewSample sample;
};

/// @brief 描画先を決定した MeshPass の後で露出計算と表示変換を登録する
[[nodiscard]] Result<void> add_scene_post_process(FrameGraph &a_graph, bool a_secondary,
    std::function<ScenePostFrame()> a_snapshot);
} // namespace cue::dx12

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include <Math/Projection.h>
#include <RenderData/RenderScene.h>

namespace cue::dx12
{
// StaticMesh.hlsl の Grid と一緒に変更する
inline constexpr std::uint32_t k_clusterColumns = 16;
inline constexpr std::uint32_t k_clusterRows = 9;
inline constexpr std::uint32_t k_clusterDepth = 16;
inline constexpr std::uint32_t k_clusterCount = k_clusterColumns * k_clusterRows * k_clusterDepth;
inline constexpr std::uint32_t k_clusterLightLimit = 64;
inline constexpr std::uint32_t k_clusterOverflow = (std::numeric_limits<std::uint32_t>::max)();

struct ClusterLightRange final
{
    std::uint32_t first = 0;
    std::uint32_t count = 0;
};

struct ClusterLightParameters final
{
    float inverseWidth = 0.0f;
    float inverseHeight = 0.0f;
    float logNear = 0.0f;
    float logDepthScale = 0.0f;
};

struct ClusterLightGrid final
{
    std::array<ClusterLightRange, k_clusterCount> ranges{};
    std::vector<std::uint32_t> indices;
};

/// @brief 誤差の小さい Camera だけをクラスタに使い、その他では Forward へ戻す
[[nodiscard]] inline bool get_cluster_parameters(const RenderCameraData &a_camera, std::uint32_t a_width,
                                                 std::uint32_t a_height, ClusterLightParameters &a_parameters) noexcept
{
    if (a_width == 0 || a_height == 0 || !math::is_finite(a_camera.view) || !std::isfinite(a_camera.nearClip) ||
        !std::isfinite(a_camera.farClip) || a_camera.nearClip <= 0.0f || a_camera.farClip <= a_camera.nearClip)
    {
        return false;
    }
    const auto &view = a_camera.view.values;
    if (view[0][3] != 0.0f || view[1][3] != 0.0f || view[2][3] != 0.0f || view[3][3] != 1.0f)
    {
        return false;
    }
    const auto nearLog = std::log2(double(a_camera.nearClip));
    const auto depthLog = std::log2(double(a_camera.farClip)) - nearLog;
    // PS 側の Float 丸めで Depth 境界を分離できない狭い範囲では全ライトを使う
    if (depthLog < 1e-3)
    {
        return false;
    }
    a_parameters = {1.0f / float(a_width), 1.0f / float(a_height), float(nearLog),
                    float(double(k_clusterDepth) / depthLog)};
    return true;
}

/// @brief CPU と Pixel Shader の境界の丸めが異なる場合も、両隣の枠を含める
[[nodiscard]] inline std::array<std::uint32_t, 2> cluster_interval(double a_min, double a_max,
                                                                  std::uint32_t a_count) noexcept
{
    return {static_cast<std::uint32_t>(std::clamp(a_min - 1.0, 0.0, double(a_count - 1))),
            static_cast<std::uint32_t>(std::clamp(a_max + 1.0, 0.0, double(a_count - 1)))};
}

/// @brief Sphere を外包する View 空間の区間を座標軸ごとに投影する
[[nodiscard]] inline std::array<double, 2> project_cluster_interval(double a_min, double a_max, double a_near,
                                                                    double a_far, double a_projection) noexcept
{
    return {(std::min)(a_min / a_near, a_min / a_far) * a_projection,
            (std::max)(a_max / a_near, a_max / a_far) * a_projection};
}

/// @brief XY Tile と対数 Depth の組ごとに、到達し得る点光源を入力と同じ順で詰める
[[nodiscard]] inline ClusterLightGrid build_cluster_light_grid(
    const RenderCameraData &a_camera, float a_aspect, const ClusterLightParameters &a_parameters,
    std::span<const RenderPointLight> a_lights)
{
    ClusterLightGrid grid;
    const auto projection = math::perspective_rh_zo(a_camera.verticalFovRadians, a_aspect, a_camera.nearClip,
                                                    a_camera.farClip);
    if (!projection.has_value())
    {
        // 投影が作れない場合は各 Pixel が従来と同じ点光源リストを評価する
        for (auto &range : grid.ranges)
        {
            range.count = k_clusterOverflow;
        }
        return grid;
    }
    const auto &view = a_camera.view.values;
    const auto &projectionValues = projection.try_value()->values;
    std::array<double, 3> axisLengths{};
    for (std::size_t axis = 0; axis < axisLengths.size(); ++axis)
    {
        axisLengths[axis] = std::hypot(double(view[0][axis]), double(view[1][axis]), double(view[2][axis]));
    }
    // 小規模 Scene では全クラスタに上限件数分を確保する必要がない
    const auto capacityPerCluster = (std::min)(a_lights.size(), std::size_t{k_clusterLightLimit});
    std::vector<std::uint32_t> slots(k_clusterCount * capacityPerCluster);
    for (std::uint32_t lightIndex = 0; lightIndex < a_lights.size(); ++lightIndex)
    {
        const auto &light = a_lights[lightIndex];
        if (light.range <= 0.0f || light.intensity == 0.0f)
        {
            continue;
        }
        std::array<double, 3> centers{};
        std::array<double, 3> extents{};
        for (std::size_t axis = 0; axis < centers.size(); ++axis)
        {
            const double x = double(light.position.x) * view[0][axis];
            const double y = double(light.position.y) * view[1][axis];
            const double z = double(light.position.z) * view[2][axis];
            const double translation = view[3][axis];
            centers[axis] = x + y + z + translation;
            // World と View の Float 演算を別々に行う GPU 側の誤差を、外側に膨らませる
            constexpr double k_roundingAllowance = 8.0 * std::numeric_limits<float>::epsilon();
            extents[axis] = double(light.range) * axisLengths[axis] +
                            k_roundingAllowance * (std::abs(x) + std::abs(y) + std::abs(z) + std::abs(translation));
        }
        const auto nearDepth = (std::max)(double(a_camera.nearClip), -centers[2] - extents[2]);
        const auto farDepth = (std::min)(double(a_camera.farClip), -centers[2] + extents[2]);
        if (nearDepth > farDepth)
        {
            continue;
        }
        const auto depth = cluster_interval(
            (std::log2(nearDepth) - a_parameters.logNear) * a_parameters.logDepthScale,
            (std::log2(farDepth) - a_parameters.logNear) * a_parameters.logDepthScale, k_clusterDepth);
        const auto x = project_cluster_interval(centers[0] - extents[0], centers[0] + extents[0], nearDepth, farDepth,
                                                projectionValues[0][0]);
        const auto y = project_cluster_interval(centers[1] - extents[1], centers[1] + extents[1], nearDepth, farDepth,
                                                projectionValues[1][1]);
        constexpr double k_xEdge = 1.0 + 2.0 / k_clusterColumns;
        constexpr double k_yEdge = 1.0 + 2.0 / k_clusterRows;
        if (x[0] > k_xEdge || x[1] < -k_xEdge || y[0] > k_yEdge || y[1] < -k_yEdge)
        {
            continue;
        }
        const auto columns = cluster_interval((x[0] * 0.5 + 0.5) * k_clusterColumns,
                                              (x[1] * 0.5 + 0.5) * k_clusterColumns, k_clusterColumns);
        const auto rows = cluster_interval((0.5 - y[1] * 0.5) * k_clusterRows,
                                           (0.5 - y[0] * 0.5) * k_clusterRows, k_clusterRows);
        for (auto slab = depth[0]; slab <= depth[1]; ++slab)
        {
            for (auto row = rows[0]; row <= rows[1]; ++row)
            {
                for (auto column = columns[0]; column <= columns[1]; ++column)
                {
                    const auto index = (slab * k_clusterRows + row) * k_clusterColumns + column;
                    auto &count = grid.ranges[index].count;
                    if (count < k_clusterLightLimit)
                    {
                        slots[index * capacityPerCluster + count] = lightIndex;
                        ++count;
                    }
                    else
                    {
                        // 混雑したクラスタだけ Forward に戻してライトを欠落させない
                        count = k_clusterOverflow;
                    }
                }
            }
        }
    }
    std::size_t indexCount = 0;
    for (const auto &range : grid.ranges)
    {
        indexCount += range.count != k_clusterOverflow ? range.count : 0;
    }
    grid.indices.reserve(indexCount);
    for (std::uint32_t index = 0; index < k_clusterCount; ++index)
    {
        auto &range = grid.ranges[index];
        if (range.count != 0 && range.count != k_clusterOverflow)
        {
            range.first = static_cast<std::uint32_t>(grid.indices.size());
            const auto first = slots.begin() + index * capacityPerCluster;
            grid.indices.insert(grid.indices.end(), first, first + range.count);
        }
    }
    return grid;
}
} // namespace cue::dx12

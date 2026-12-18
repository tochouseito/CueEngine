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
#include <Math/VectorOperations.h>
#include <RenderData/RenderScene.h>
#include <RenderData/SceneLightingMode.h>

namespace cue::dx12
{
inline constexpr std::uint32_t k_clusterOverflow = (std::numeric_limits<std::uint32_t>::max)();
// GPU 枠の View ごとの Index Buffer 予算。密度の偏りはクラスタ全体で容量を融通する
inline constexpr std::size_t k_clusterLightIndexBudget = 8 * 1024 * 1024 / sizeof(std::uint32_t);
inline constexpr double k_clusterRoundoff = 16.0 * std::numeric_limits<float>::epsilon();

/// @brief 全クラスタから全灯を参照した場合でも、View の転送予算内に収まる容量を返す
[[nodiscard]] inline std::size_t cluster_light_index_capacity(std::size_t a_lightCount,
                                                              const SceneClusterGrid &a_grid) noexcept
{
    return (std::min)((std::min)(a_lightCount, k_maxRenderPointLights) * a_grid.count(), k_clusterLightIndexBudget);
}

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
    SceneClusterGrid grid;
};

struct ClusterLightGrid final
{
    std::vector<ClusterLightRange> ranges;
    std::vector<std::uint32_t> indices;
};

/// @brief 誤差の小さい Camera だけをクラスタに使い、その他では Forward へ戻す
[[nodiscard]] inline bool get_cluster_parameters(const RenderCameraData &a_camera, std::uint32_t a_width,
                                                 std::uint32_t a_height, const SceneClusterGrid &a_grid,
                                                 ClusterLightParameters &a_parameters) noexcept
{
    if (!a_grid.is_valid() || a_width == 0 || a_height == 0 || !math::is_finite(a_camera.view) ||
        !std::isfinite(a_camera.nearClip) ||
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
                    float(double(a_grid.depthSlices) / depthLog), a_grid};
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

/// @brief Shader の対数 Depth を逆算し、境界の Float 丸めを含む奥行き範囲を作る
[[nodiscard]] inline std::vector<std::array<double, 2>> cluster_depth_bounds(
    const ClusterLightParameters &a_parameters, double a_near, double a_far)
{
    const auto count = a_parameters.grid.depthSlices;
    const double logNear = a_parameters.logNear;
    const double logStep = 1.0 / a_parameters.logDepthScale;
    const double padding = k_clusterRoundoff * (1.0 + std::abs(logNear) + count * logStep);
    std::vector<std::array<double, 2>> bounds(count);
    for (std::uint32_t slice = 0; slice < count; ++slice)
    {
        const double nearDepth = slice == 0 ? a_near : std::exp2(logNear + slice * logStep);
        const double farDepth = slice + 1 == count ? a_far : std::exp2(logNear + (slice + 1) * logStep);
        bounds[slice] = {nearDepth * (1.0 - padding), farDepth * (1.0 + padding)};
    }
    return bounds;
}

/// @brief 各タイルの四隅を手前と奥に投影し、クラスタ AABB の一軸を構成する
[[nodiscard]] inline std::vector<std::array<double, 2>> cluster_tile_bounds(
    std::span<const std::array<double, 2>> a_depths, std::uint32_t a_count,
    double a_projection, double a_inverseExtent)
{
    // 画面座標と頂点の量子化を含めるため、タイルを両側に 1 Pixel 広げる
    const double padding = 2.0 * a_inverseExtent + k_clusterRoundoff;
    std::vector<std::array<double, 2>> bounds(a_depths.size() * a_count);
    for (std::size_t slice = 0; slice < a_depths.size(); ++slice)
    {
        const auto [nearDepth, farDepth] = a_depths[slice];
        for (std::uint32_t tile = 0; tile < a_count; ++tile)
        {
            const double start = (2.0 * tile / a_count - 1.0) / a_projection;
            const double end = (2.0 * (tile + 1) / a_count - 1.0) / a_projection;
            const double margin = padding / std::abs(a_projection);
            const double lower = (std::min)(start, end) - margin;
            const double upper = (std::max)(start, end) + margin;
            bounds[slice * a_count + tile] = {(std::min)(lower * nearDepth, lower * farDepth),
                                             (std::max)(upper * nearDepth, upper * farDepth)};
        }
    }
    return bounds;
}

/// @brief View に拡縮や Shear があっても、変換後の点光源を外包する球の半径倍率を返す
[[nodiscard]] inline double cluster_light_radius_scale(const math::float4x4 &a_view) noexcept
{
    const auto &view = a_view.values;
    const std::array columns = {math::double3{view[0][0], view[1][0], view[2][0]},
                                math::double3{view[0][1], view[1][1], view[2][1]},
                                math::double3{view[0][2], view[1][2], view[2][2]}};
    // Gram 行列の行ごとの絶対値の和は最大固有値の上界になる
    double largest = 0.0;
    for (const auto &column : columns)
    {
        const double rowSum = std::abs(math::dot(column, columns[0])) + std::abs(math::dot(column, columns[1])) +
                              std::abs(math::dot(column, columns[2]));
        largest = (std::max)(largest, rowSum);
    }
    return std::sqrt(largest) * (1.0 + k_clusterRoundoff);
}

/// @brief 球中心からクラスタ AABB の最近点までの距離の一軸分を返す
[[nodiscard]] inline double cluster_axis_distance(double a_center, const std::array<double, 2> &a_bounds) noexcept
{
    return a_center - std::clamp(a_center, a_bounds[0], a_bounds[1]);
}

/// @brief 検証済み Grid に対して、到達し得る点光源を入力と同じ順で詰める
[[nodiscard]] inline ClusterLightGrid build_cluster_light_grid(
    const RenderCameraData &a_camera, float a_aspect, const ClusterLightParameters &a_parameters,
    std::span<const RenderPointLight> a_pointLights, std::span<const RenderSpotLight> a_spotLights = {})
{
    ClusterLightGrid grid;
    const auto &dimensions = a_parameters.grid;
    grid.ranges.resize(dimensions.count());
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
    const double radiusScale = cluster_light_radius_scale(a_camera.view);
    // Clip の端は Float 投影行列で決まる。Far の係数差が丸め誤差に埋もれる場合は最終 Slice で全点光源を使う
    constexpr double k_clipRoundoff = 4.0 * std::numeric_limits<float>::epsilon();
    const double depthScale = -double(projectionValues[2][2]);
    const double depthOffset = -double(projectionValues[3][2]);
    const double minClipDepth = depthOffset * (1.0 - k_clipRoundoff) / (depthScale * (1.0 + k_clipRoundoff));
    const double farSlope = (depthScale - 1.0) - k_clipRoundoff * (depthScale + 1.0);
    const bool hasFiniteFar = farSlope > 0.0;
    const double maxClipDepth = hasFiniteFar ? depthOffset * (1.0 + k_clipRoundoff) / farSlope : a_camera.farClip;
    if (!hasFiniteFar)
    {
        const auto lastSlice = std::span{grid.ranges}.last(dimensions.columns * dimensions.rows);
        std::ranges::fill(lastSlice, ClusterLightRange{0, k_clusterOverflow});
    }
    // AABB の XY 範囲は Depth と各軸のタイルだけで決まるため、別軸の範囲と組み合わせて使う
    const auto depthBounds = cluster_depth_bounds(a_parameters, (std::min)(double(a_camera.nearClip), minClipDepth),
                                                   (std::max)(double(a_camera.farClip), maxClipDepth));
    const auto columnBounds = cluster_tile_bounds(depthBounds, dimensions.columns, projectionValues[0][0],
                                                  a_parameters.inverseWidth);
    const auto rowBounds = cluster_tile_bounds(depthBounds, dimensions.rows, -projectionValues[1][1],
                                               a_parameters.inverseHeight);
    struct LightCoverage final
    {
        std::uint32_t lightIndex;
        math::double3 center;
        double radiusSquared;
        std::array<std::uint32_t, 2> depth;
        std::array<std::uint32_t, 2> rows;
        std::array<std::uint32_t, 2> columns;
    };
    std::vector<LightCoverage> coverage;
    const auto lightCount = a_pointLights.size() + a_spotLights.size();
    coverage.reserve(lightCount);
    const auto cullableSlices = hasFiniteFar ? dimensions.depthSlices : dimensions.depthSlices - 1;
    const auto forEachCluster = [&](const LightCoverage &a_light, const auto &a_visit)
    {
        for (auto slab = a_light.depth[0]; slab <= a_light.depth[1] && slab < cullableSlices; ++slab)
        {
            const double dz = cluster_axis_distance(a_light.center.z, depthBounds[slab]);
            const double afterDepth = a_light.radiusSquared - dz * dz;
            if (afterDepth < 0.0)
            {
                continue;
            }
            for (auto row = a_light.rows[0]; row <= a_light.rows[1]; ++row)
            {
                const auto rowIndex = slab * dimensions.rows + row;
                const double dy = cluster_axis_distance(a_light.center.y, rowBounds[rowIndex]);
                const double afterRow = afterDepth - dy * dy;
                if (afterRow < 0.0)
                {
                    continue;
                }
                for (auto column = a_light.columns[0]; column <= a_light.columns[1]; ++column)
                {
                    const auto columnIndex = slab * dimensions.columns + column;
                    const double dx = cluster_axis_distance(a_light.center.x, columnBounds[columnIndex]);
                    if (dx * dx <= afterRow)
                    {
                        a_visit(rowIndex * dimensions.columns + column);
                    }
                }
            }
        }
    };
    // スポット光の角度は Shader で判定する。ここでは到達範囲の球で点光源と同じ索引を構築する
    const auto appendCoverage = [&](const auto &a_light, std::uint32_t a_lightIndex)
    {
        if (a_light.range <= 0.0f || a_light.intensity == 0.0f)
        {
            return;
        }
        math::double3 center{};
        math::double3 error{};
        for (std::size_t axis = 0; axis < math::double3::k_dimension; ++axis)
        {
            const double x = double(a_light.position.x) * view[0][axis];
            const double y = double(a_light.position.y) * view[1][axis];
            const double z = double(a_light.position.z) * view[2][axis];
            const double translation = view[3][axis];
            center[axis] = x + y + z + translation;
            error[axis] = k_clusterRoundoff * (std::abs(x) + std::abs(y) + std::abs(z) + std::abs(translation));
        }
        // 右手系 View の -Z をクラスタと同じ正の奥行きにし、Float 演算の誤差を中心の余裕に含める
        center.z = -center.z;
        const double radius = double(a_light.range) * radiusScale + error.x + error.y + error.z;
        const auto nearDepth = (std::max)(depthBounds.front()[0], center.z - radius);
        const auto farDepth = (std::min)(depthBounds.back()[1], center.z + radius);
        if (nearDepth > farDepth)
        {
            return;
        }
        const auto depth = cluster_interval(
            (std::log2(nearDepth) - a_parameters.logNear) * a_parameters.logDepthScale,
            (std::log2(farDepth) - a_parameters.logNear) * a_parameters.logDepthScale, dimensions.depthSlices);
        const auto x = project_cluster_interval(center.x - radius, center.x + radius, nearDepth, farDepth,
                                                projectionValues[0][0]);
        const auto y = project_cluster_interval(center.y - radius, center.y + radius, nearDepth, farDepth,
                                                projectionValues[1][1]);
        const double xEdge = 1.0 + 2.0 / dimensions.columns + 2.0 * a_parameters.inverseWidth + k_clusterRoundoff;
        const double yEdge = 1.0 + 2.0 / dimensions.rows + 2.0 * a_parameters.inverseHeight + k_clusterRoundoff;
        if (x[0] > xEdge || x[1] < -xEdge || y[0] > yEdge || y[1] < -yEdge)
        {
            return;
        }
        const auto columns = cluster_interval((x[0] * 0.5 + 0.5) * dimensions.columns,
                                              (x[1] * 0.5 + 0.5) * dimensions.columns, dimensions.columns);
        const auto rows = cluster_interval((0.5 - y[1] * 0.5) * dimensions.rows,
                                           (0.5 - y[0] * 0.5) * dimensions.rows, dimensions.rows);
        coverage.push_back({a_lightIndex, center, radius * radius, depth, rows, columns});
        forEachCluster(coverage.back(), [&](auto a_index) { ++grid.ranges[a_index].count; });
    };
    std::uint32_t lightIndex = 0;
    for (const auto &light : a_pointLights)
    {
        appendCoverage(light, lightIndex++);
    }
    for (const auto &light : a_spotLights)
    {
        appendCoverage(light, lightIndex++);
    }
    // Prefix Sum で実際に使う領域だけ確保する。予算に入り切らないクラスタは全ライトを評価する
    const auto capacity = cluster_light_index_capacity(lightCount, dimensions);
    std::size_t indexCount = 0;
    for (auto &range : grid.ranges)
    {
        if (range.count > capacity - indexCount)
        {
            range.count = k_clusterOverflow;
            continue;
        }
        range.first = static_cast<std::uint32_t>(indexCount);
        indexCount += range.count;
    }
    grid.indices.resize(indexCount);
    std::vector<std::uint32_t> written(grid.ranges.size());
    for (const auto &light : coverage)
    {
        forEachCluster(light, [&](auto a_index)
        {
            const auto &range = grid.ranges[a_index];
            if (range.count != k_clusterOverflow)
            {
                grid.indices[range.first + written[a_index]++] = light.lightIndex;
            }
        });
    }
    return grid;
}
} // namespace cue::dx12

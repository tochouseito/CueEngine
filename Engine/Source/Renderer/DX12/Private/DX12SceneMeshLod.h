#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include <Assets/MeshOptimization.h>
#include <Math/Matrix4x4.h>

namespace cue::dx12
{
/// @brief Section の最も手前側の画素誤差を見積もり、許容内で最少 Index の範囲を選ぶ
/// 画面端補正は通常選んだ段より粗くし、近面に交差する Bounds は補正しない
/// 返す Pointer は入力 LOD が所有し、nullptr は LOD0 を表す
[[nodiscard]] inline const MeshLodRange *select_scene_mesh_lod(const meshSectionLods &a_lods,
    math::double3 a_center, double a_radius, const math::float4x4 &a_wvp, std::uint32_t a_width,
    std::uint32_t a_height, float a_bias, bool a_usesDistance = false, bool a_usesScreenEdgeLod = false) noexcept
{
    const std::array<std::uint32_t, 2> viewport{a_width, a_height};
    if (a_width == 0 || a_height == 0 || !std::isfinite(a_bias))
    {
        return nullptr;
    }
    const auto &m = a_wvp.values;
    const auto centerAt = [&](std::size_t a_column)
    {
        return a_center.x * m[0][a_column] + a_center.y * m[1][a_column] +
               a_center.z * m[2][a_column] + m[3][a_column];
    };
    const auto normAt = [&](std::size_t a_column)
    {
        return std::hypot(double(m[0][a_column]), double(m[1][a_column]), double(m[2][a_column]));
    };
    const auto centerW = centerAt(3);
    const auto withScreenEdgeBias = [&](std::size_t a_baseLod) noexcept -> const MeshLodRange *
    {
        constexpr double k_screenEdgeRadius = 0.6;
        constexpr double k_outerScreenEdgeRadius = 0.9;
        constexpr double k_largeProjectedRadius = 0.35;
        constexpr std::size_t k_maxScreenEdgeLod = 2;
        const auto *base = a_baseLod == 0 ? nullptr : &a_lods[a_baseLod - 1];
        if (!a_usesScreenEdgeLod || a_baseLod >= k_maxScreenEdgeLod || !(centerW > 0.0))
        {
            return base;
        }
        const auto ndcRadius = std::hypot(centerAt(0), centerAt(1)) / centerW;
        if (!(ndcRadius >= k_screenEdgeRadius))
        {
            return base;
        }
        // 球が近面を横切るときは、中心が画面端にあっても見えている部分が大きい
        if (!(centerAt(2) > a_radius * normAt(2)) || !(centerW > a_radius * normAt(3)))
        {
            return base;
        }
        const auto projectedRadius = a_radius * normAt(1) / centerW;
        const auto bias = ndcRadius >= k_outerScreenEdgeRadius && projectedRadius < k_largeProjectedRadius ? 2u : 1u;
        // 対象の段が生成されていないときは、選択済みの段まで細かい方へ戻る
        for (auto lod = (std::min)(a_baseLod + bias, k_maxScreenEdgeLod); lod > a_baseLod; --lod)
        {
            if (a_lods[lod - 1].indices.indexCount != 0)
            {
                return &a_lods[lod - 1];
            }
        }
        return base;
    };
    if (a_usesDistance)
    {
        // Perspective 行列の clip W は View 前方への距離。画面解像度や自動 LOD Bias に依存させない
        for (auto lod = a_lods.size(); lod > 0; --lod)
        {
            const auto &level = a_lods[lod - 1];
            if (level.indices.indexCount != 0 && centerW >= level.switchDistanceMeters)
            {
                return withScreenEdgeBias(lod);
            }
        }
        return withScreenEdgeBias(0);
    }
    const double normW = normAt(3);
    const double normZ = normAt(2);
    const double minW = centerW - a_radius * normW;
    const double minZ = centerAt(2) - a_radius * normZ;
    if (minW <= 0.0 || minZ <= 0.0)
    {
        return nullptr;
    }
    const auto limit = 1.25 * std::exp2(std::clamp(a_bias, -4.0f, 4.0f));
    for (auto lod = a_lods.size(); lod > 0; --lod)
    {
        const auto &level = a_lods[lod - 1];
        if (level.indices.indexCount == 0)
        {
            continue;
        }
        const double error = level.error;
        const double adjustedW = minW - error * normW;
        if (adjustedW <= 0.0 || minZ <= error * normZ)
        {
            continue;
        }
        double screenError = 0.0;
        for (std::size_t axis = 0; axis < viewport.size(); ++axis)
        {
            const double norm = normAt(axis);
            const double maxNdc = (std::abs(centerAt(axis)) + a_radius * norm) / minW;
            const double pixels = error * (norm + maxNdc * normW) / adjustedW * viewport[axis] * 0.5;
            screenError = (std::max)(screenError, pixels);
        }
        if (screenError <= limit)
        {
            return withScreenEdgeBias(lod);
        }
    }
    return withScreenEdgeBias(0);
}
} // namespace cue::dx12

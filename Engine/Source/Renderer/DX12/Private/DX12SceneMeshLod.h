#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include <Assets/MeshOptimization.h>
#include <Math/Matrix4x4.h>

namespace cue::dx12
{
/// @brief Section の最も手前側の画素誤差を見積もり、許容内で最少 Index の範囲を選ぶ
/// 返す Pointer は入力 LOD が所有する。近面に交差する場合と誤差が大きい場合は LOD0 を使う
[[nodiscard]] inline const MeshLodRange *select_scene_mesh_lod(const meshSectionLods &a_lods,
    math::double3 a_center, double a_radius, const math::float4x4 &a_wvp, std::uint32_t a_width,
    std::uint32_t a_height, float a_bias) noexcept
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
    const double normW = normAt(3);
    const double minW = centerAt(3) - a_radius * normW;
    const double minZ = centerAt(2) - a_radius * normAt(2);
    if (minW <= 0.0 || minZ <= 0.0)
    {
        return nullptr;
    }
    const auto limit = 1.25 * std::exp2(std::clamp(a_bias, -4.0f, 4.0f));
    for (auto level = a_lods.rbegin(); level != a_lods.rend(); ++level)
    {
        if (level->indices.indexCount == 0)
        {
            continue;
        }
        const double error = level->error;
        const double adjustedW = minW - error * normW;
        if (adjustedW <= 0.0 || minZ <= error * normAt(2))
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
            return &*level;
        }
    }
    return nullptr;
}
} // namespace cue::dx12

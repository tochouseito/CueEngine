#pragma once

#include <array>
#include <cmath>
#include <cstddef>

namespace cue
{
/// @brief DDS の +X、-X、+Y、-Y、+Z、-Z の各面から、単位長のサンプル方向を求める
inline std::array<float, 3> cubemap_direction(std::size_t a_face, float a_u, float a_v) noexcept
{
    const std::array<std::array<float, 3>, 6> faces{{
        {1.0f, -a_v, -a_u}, {-1.0f, -a_v, a_u}, {a_u, 1.0f, a_v},
        {a_u, -1.0f, -a_v}, {a_u, -a_v, 1.0f}, {-a_u, -a_v, -1.0f},
    }};
    const auto &direction = faces[a_face];
    const float inverseLength = 1.0f / std::sqrt(1.0f + a_u * a_u + a_v * a_v);
    return {direction[0] * inverseLength, direction[1] * inverseLength, direction[2] * inverseLength};
}
} // namespace cue

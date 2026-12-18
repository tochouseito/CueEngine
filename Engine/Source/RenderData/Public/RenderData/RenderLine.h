#pragma once

#include <cstddef>

#include <Math/Vector3.h>
#include <Math/Vector4.h>

namespace cue
{
/// @brief 一つの線分と線形 RGBA の所有値。描画 Snapshot では両端を World 座標で指定する
struct RenderLine final
{
    math::float3 start{};
    math::float3 end{0.0f, 1.0f, 0.0f};
    math::float4 color{1.0f, 1.0f, 1.0f, 1.0f};

    /// @brief 同一の線を Undo 履歴に重ねない
    [[nodiscard]] bool operator==(const RenderLine &) const noexcept = default;
};

inline constexpr std::size_t k_maxRenderLines = 4096;

/// @brief Scene の保存値と描画 Snapshot には有限の座標・表示範囲内の RGBA を使う
[[nodiscard]] inline bool is_valid_render_line(const RenderLine &a_line) noexcept
{
    const auto &color = a_line.color;
    return math::is_finite(a_line.start) && math::is_finite(a_line.end) &&
           color.x >= 0.0f && color.x <= 1.0f && color.y >= 0.0f && color.y <= 1.0f &&
           color.z >= 0.0f && color.z <= 1.0f && color.w >= 0.0f && color.w <= 1.0f;
}
} // namespace cue

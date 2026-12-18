#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <Assets/MeshData.h>
#include <Math/Matrix4x4.h>

namespace cue::dx12
{
/// @brief 実際の不透明描画に使う三角形。firstIndex は元の描画区画への逆引きに使う
struct SceneOccluderTriangle final
{
    std::array<math::float3, 3> vertices;
    std::uint32_t firstIndex;
};

/// @brief 大きな三角形を限られた数だけ保持する。準備できなければ遮蔽物なしとして扱う
[[nodiscard]] std::vector<SceneOccluderTriangle> select_scene_occluders(const MeshData &a_mesh) noexcept;

/// @brief 今 Frame の不透明幾何だけを用いる CPU 深度 Pyramid
/// レンダリングされることを呼出側が保証する三角形だけを追加する
class SceneHiZ final
{
public:
    /// @brief Viewport の画素精度を借り、各セルを未被覆の状態にする
    SceneHiZ(std::uint32_t a_width, std::uint32_t a_height) noexcept;

    /// @brief 実ラスタより狭い範囲かつ奥側の深度だけを記録し、深度を改善した場合だけ true を返す
    [[nodiscard]] bool rasterize(const SceneOccluderTriangle &a_triangle, const math::float4x4 &a_wvp) noexcept;

    /// @brief セルの最大深度を上位 Level に集約する。最後の rasterize の後に一度だけ呼ぶ
    void finish() noexcept;

    /// @brief Bounds 全体が確実に奥にある場合だけ true を返す。finish の後に呼ぶ
    [[nodiscard]] bool occludes(math::double3 a_lower, math::double3 a_upper,
                                const math::float4x4 &a_wvp) const noexcept;

    /// @brief 今 Frame に追加のラスタ作業を受け付けるか返す
    [[nodiscard]] bool has_budget() const noexcept;

private:
    static constexpr std::uint32_t k_side = 64;
    static constexpr std::uint32_t k_levelCount = 7;
    static constexpr std::uint32_t k_cells = (4 * k_side * k_side - 1) / 3;

    struct Region final
    {
        std::uint32_t left;
        std::uint32_t top;
        std::uint32_t right;
        std::uint32_t bottom;
    };

    /// @brief 候補と交差する Tile のみを降り、部分被覆を完全被覆として解釈しない
    [[nodiscard]] bool occluded_region(const Region &a_region, double a_depth, std::uint32_t a_level,
                                       std::uint32_t a_x, std::uint32_t a_y) const noexcept;

    /// @brief Level 列の先頭 Cell を返す
    [[nodiscard]] static std::uint32_t level_offset(std::uint32_t a_level) noexcept;

    std::array<float, k_cells> m_depth;
    double m_pixelMarginX;
    double m_pixelMarginY;
    std::uint32_t m_cellsRemaining = k_side * k_side * 48;
    std::uint32_t m_trianglesRemaining = 1024;
    bool m_isComplete = false;
    bool m_hasDepth = false;
};
} // namespace cue::dx12

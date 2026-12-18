#include "DX12SceneHiZ.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>
#include <optional>

namespace cue::dx12
{
namespace
{
constexpr auto k_floatEpsilon = static_cast<double>(std::numeric_limits<float>::epsilon());
constexpr double k_depthMargin = 32 * k_floatEpsilon;

struct Projection final
{
    double x;
    double y;
    double depth;
    double xError;
    double yError;
    double depthError;
};

/// @brief GPU と同じ Clip 変換を Double で評価し、Shader の Float 計算誤差を過大評価する
[[nodiscard]] std::optional<Projection> project(math::double3 a_point, const math::float4x4 &a_wvp,
                                                double a_halfSide) noexcept
{
    const std::array local{a_point.x, a_point.y, a_point.z, 1.0};
    std::array<double, 4> clip{};
    std::array<double, 4> error{};
    for (std::size_t column = 0; column < clip.size(); ++column)
    {
        double magnitude = 0;
        for (std::size_t row = 0; row < local.size(); ++row)
        {
            const auto product = local[row] * a_wvp.values[row][column];
            clip[column] += product;
            magnitude += std::abs(product);
        }
        if (!std::isfinite(magnitude) || magnitude > (std::numeric_limits<float>::max)() / 2.0)
        {
            return {};
        }
        error[column] = 16 * k_floatEpsilon * magnitude + 8 * (std::numeric_limits<float>::min)();
    }
    const auto safeW = clip[3] - error[3];
    // Near/Far Clip をまたぐ三角形や候補は、Shader と Clip の一致が保証できるまで除外しない
    if (safeW <= 0 || clip[2] <= error[2] || clip[2] + error[2] >= safeW)
    {
        return {};
    }
    const auto x = clip[0] / clip[3];
    const auto y = clip[1] / clip[3];
    const auto depth = clip[2] / clip[3];
    const double xError = a_halfSide * (error[0] + std::abs(x) * error[3]) / safeW;
    const double yError = a_halfSide * (error[1] + std::abs(y) * error[3]) / safeW;
    const double depthError = (error[2] + depth * error[3]) / safeW;
    if (std::abs(x) > 64 || std::abs(y) > 64 || xError > 0.25 || yError > 0.25 || depthError > 0.001)
    {
        return {};
    }
    return Projection{(x + 1) * a_halfSide, (1 - y) * a_halfSide, depth, xError, yError, depthError};
}

/// @brief Render Target の Y が下向きの座標で、Edge の符号付き面積を返す
[[nodiscard]] double edge(const Projection &a_first, const Projection &a_second, double a_x, double a_y) noexcept
{
    return (a_second.x - a_first.x) * (a_y - a_first.y) -
           (a_second.y - a_first.y) * (a_x - a_first.x);
}

/// @brief 頂点と Edge の丸めを加味して、指定 Cell 全体が三角形の内側か確認する
[[nodiscard]] bool covers_cell(const std::array<Projection, 3> &a_triangle, double a_x, double a_y,
                               double a_marginX, double a_marginY) noexcept
{
    for (std::size_t index = 0; index < a_triangle.size(); ++index)
    {
        const auto &first = a_triangle[index];
        const auto &second = a_triangle[(index + 1) % a_triangle.size()];
        const double dx = second.x - first.x;
        const double dy = second.y - first.y;
        // 各 Edge から最もはみ出しやすい四隅の一つを使う
        const auto cornerX = a_x + (dy <= 0 ? 1.0 : 0.0);
        const auto cornerY = a_y + (dx >= 0 ? 1.0 : 0.0);
        const auto ex0 = first.xError + a_marginX;
        const auto ey0 = first.yError + a_marginY;
        const auto ex = ex0 + second.xError + a_marginX;
        const auto ey = ey0 + second.yError + a_marginY;
        const double error = std::abs(dx) * ey0 + std::abs(dy) * ex0 +
                             ex * (std::abs(cornerY - first.y) + ey0) +
                             ey * (std::abs(cornerX - first.x) + ex0);
        if (edge(first, second, cornerX, cornerY) >= -error)
        {
            return false;
        }
    }
    return true;
}

/// @brief Local 面積を比較するための倍精度外積の二乗長を返す
[[nodiscard]] double area_squared(const SceneOccluderTriangle &a_triangle) noexcept
{
    const auto &a = a_triangle.vertices[0];
    const auto &b = a_triangle.vertices[1];
    const auto &c = a_triangle.vertices[2];
    const math::double3 ab{double(b.x) - a.x, double(b.y) - a.y, double(b.z) - a.z};
    const math::double3 ac{double(c.x) - a.x, double(c.y) - a.y, double(c.z) - a.z};
    const auto crossX = ab.y * ac.z - ab.z * ac.y;
    const auto crossY = ab.z * ac.x - ab.x * ac.z;
    const auto crossZ = ab.x * ac.y - ab.y * ac.x;
    return crossX * crossX + crossY * crossY + crossZ * crossZ;
}
} // namespace

std::vector<SceneOccluderTriangle> select_scene_occluders(const MeshData &a_mesh) noexcept
{
    struct RatedTriangle final
    {
        SceneOccluderTriangle triangle;
        double score;
    };
    constexpr std::size_t k_triangleLimit = 128;
    constexpr std::size_t k_sampleLimit = 65536;
    const auto fartherFirst = [](const auto &a_left, const auto &a_right)
    {
        return a_left.score > a_right.score;
    };
    try
    {
        std::vector<RatedTriangle> ranked;
        const auto positions = a_mesh.positions();
        const auto select = [&](auto a_indices)
        {
            const auto triangleCount = a_indices.size() / 3;
            const auto step = (std::max)(std::size_t{1}, (triangleCount + k_sampleLimit - 1) / k_sampleLimit);
            ranked.reserve((std::min)(triangleCount, k_triangleLimit));
            for (std::size_t index = 0; index < triangleCount; index += step)
            {
                const auto first = index * 3;
                // MeshData の検証済み Index を使い、元の区画との対応も維持する
                const SceneOccluderTriangle triangle{{positions[a_indices[first]], positions[a_indices[first + 1]],
                                                      positions[a_indices[first + 2]]},
                                                     static_cast<std::uint32_t>(first)};
                const auto score = area_squared(triangle);
                if (score == 0.0 || (ranked.size() == k_triangleLimit && score <= ranked.front().score))
                {
                    continue;
                }
                if (ranked.size() == k_triangleLimit)
                {
                    std::ranges::pop_heap(ranked, fartherFirst);
                    ranked.pop_back();
                }
                ranked.push_back({triangle, score});
                std::ranges::push_heap(ranked, fartherFirst);
            }
        };
        if (a_mesh.index_format() == MeshIndexFormat::Uint16)
        {
            select(a_mesh.indices16());
        }
        else
        {
            select(a_mesh.indices32());
        }
        std::vector<SceneOccluderTriangle> occluders;
        occluders.reserve(ranked.size());
        // 大きな三角形に先に Raster 予算を渡す
        std::ranges::sort_heap(ranked, fartherFirst);
        for (const auto &entry : ranked)
        {
            occluders.push_back(entry.triangle);
        }
        return occluders;
    }
    catch (const std::bad_alloc &)
    {
        return {};
    }
}

SceneHiZ::SceneHiZ(std::uint32_t a_width, std::uint32_t a_height) noexcept
    : m_pixelMarginX(double(k_side) / (std::max)(a_width, 1u)),
      m_pixelMarginY(double(k_side) / (std::max)(a_height, 1u))
{
    m_depth.fill(1.0f);
}

bool SceneHiZ::rasterize(const SceneOccluderTriangle &a_triangle, const math::float4x4 &a_wvp) noexcept
{
    if (!has_budget() || m_isComplete)
    {
        return false;
    }
    --m_trianglesRemaining;
    std::array<Projection, 3> points{};
    double depth = 0;
    for (std::size_t index = 0; index < points.size(); ++index)
    {
        const auto &point = a_triangle.vertices[index];
        const auto view = project({point.x, point.y, point.z}, a_wvp, k_side / 2.0);
        if (!view)
        {
            return false;
        }
        points[index] = *view;
        depth = (std::max)(depth, view->depth + view->depthError + k_depthMargin);
    }
    // MeshPass の Back Cull と一致する面だけを使う。面積ほぼゼロでは Cell も覆えない
    if (edge(points[0], points[1], points[2].x, points[2].y) >= 0 || depth >= 1.0)
    {
        return false;
    }

    const auto [minX, maxX] = std::ranges::minmax_element(points, {}, &Projection::x);
    const auto [minY, maxY] = std::ranges::minmax_element(points, {}, &Projection::y);
    const auto toCell = [](double a_value)
    {
        return static_cast<std::uint32_t>(std::clamp(a_value, 0.0, double(k_side)));
    };
    const Region region{toCell(std::ceil(minX->x)), toCell(std::ceil(minY->y)),
                        toCell(std::floor(maxX->x)), toCell(std::floor(maxY->y))};
    if (region.left >= region.right || region.top >= region.bottom)
    {
        return false;
    }
    const auto work = (region.right - region.left) * (region.bottom - region.top);
    if (work > m_cellsRemaining)
    {
        return false;
    }
    m_cellsRemaining -= work;
    const auto conservativeDepth = std::nextafter(static_cast<float>(depth), 1.0f);
    bool updated = false;
    for (auto y = region.top; y < region.bottom; ++y)
    {
        for (auto x = region.left; x < region.right; ++x)
        {
            auto &stored = m_depth[y * k_side + x];
            if (conservativeDepth < stored && covers_cell(points, x, y, m_pixelMarginX, m_pixelMarginY))
            {
                stored = conservativeDepth;
                updated = true;
            }
        }
    }
    m_hasDepth |= updated;
    return updated;
}

bool SceneHiZ::has_budget() const noexcept
{
    return m_cellsRemaining != 0 && m_trianglesRemaining != 0;
}

std::uint32_t SceneHiZ::level_offset(std::uint32_t a_level) noexcept
{
    const auto side = k_side >> a_level;
    return (k_cells - (4 * side * side - 1) / 3);
}

void SceneHiZ::finish() noexcept
{
    if (m_hasDepth)
    {
        for (std::uint32_t level = 1; level < k_levelCount; ++level)
        {
            const auto side = k_side >> level;
            const auto previous = level_offset(level - 1);
            const auto current = level_offset(level);
            for (std::uint32_t y = 0; y < side; ++y)
            {
                for (std::uint32_t x = 0; x < side; ++x)
                {
                    const auto child = previous + y * 4 * side + x * 2;
                    m_depth[current + y * side + x] = (std::max)({m_depth[child], m_depth[child + 1],
                        m_depth[child + 2 * side], m_depth[child + 2 * side + 1]});
                }
            }
        }
    }
    m_isComplete = true;
}

bool SceneHiZ::occludes(math::double3 a_lower, math::double3 a_upper, const math::float4x4 &a_wvp) const noexcept
{
    if (!m_isComplete || !m_hasDepth)
    {
        return false;
    }
    double left = k_side;
    double top = k_side;
    double right = 0;
    double bottom = 0;
    double nearest = 1;
    // 全 Corner の W が正なら、透視除算後の極値もいずれかの Corner で得られる
    for (const auto x : {a_lower.x, a_upper.x})
    {
        for (const auto y : {a_lower.y, a_upper.y})
        {
            for (const auto z : {a_lower.z, a_upper.z})
            {
                const auto point = project({x, y, z}, a_wvp, k_side / 2.0);
                if (!point)
                {
                    return false;
                }
                left = (std::min)(left, point->x - point->xError - m_pixelMarginX);
                top = (std::min)(top, point->y - point->yError - m_pixelMarginY);
                right = (std::max)(right, point->x + point->xError + m_pixelMarginX);
                bottom = (std::max)(bottom, point->y + point->yError + m_pixelMarginY);
                nearest = (std::min)(nearest, point->depth - point->depthError - k_depthMargin);
            }
        }
    }
    const auto toCell = [](double a_value)
    {
        return static_cast<std::uint32_t>(std::clamp(a_value, 0.0, double(k_side)));
    };
    const Region region{toCell(std::floor(left)), toCell(std::floor(top)),
                        toCell(std::ceil(right)), toCell(std::ceil(bottom))};
    return region.left < region.right && region.top < region.bottom && nearest > 0 &&
           occluded_region(region, nearest, k_levelCount - 1, 0, 0);
}

bool SceneHiZ::occluded_region(const Region &a_region, double a_depth, std::uint32_t a_level,
                              std::uint32_t a_x, std::uint32_t a_y) const noexcept
{
    const auto left = a_x << a_level;
    const auto top = a_y << a_level;
    const auto right = (a_x + 1) << a_level;
    const auto bottom = (a_y + 1) << a_level;
    if (right <= a_region.left || left >= a_region.right || bottom <= a_region.top || top >= a_region.bottom)
    {
        return true;
    }
    const auto depth = m_depth[level_offset(a_level) + a_y * (k_side >> a_level) + a_x];
    if (depth < a_depth)
    {
        return true;
    }
    if (a_level == 0 || (left >= a_region.left && right <= a_region.right &&
                          top >= a_region.top && bottom <= a_region.bottom))
    {
        return false;
    }
    const auto next = a_level - 1;
    const auto x = a_x * 2;
    const auto y = a_y * 2;
    return occluded_region(a_region, a_depth, next, x, y) &&
           occluded_region(a_region, a_depth, next, x + 1, y) &&
           occluded_region(a_region, a_depth, next, x, y + 1) &&
           occluded_region(a_region, a_depth, next, x + 1, y + 1);
}
} // namespace cue::dx12

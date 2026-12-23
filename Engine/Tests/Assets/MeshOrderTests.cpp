#include <Assets/MeshData.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <span>
#include <utility>
#include <vector>

#include <meshoptimizer.h>

#include "../Support/MeshOrderGeometry.h"

namespace
{
/// @brief 三角形ごとの巻き順を維持して集合を比較する
auto triangles(std::span<const std::uint32_t> a_indices)
{
    std::vector<std::array<std::uint32_t, 3>> result;
    for (std::size_t i = 0; i < a_indices.size(); i += 3)
    {
        result.push_back({a_indices[i], a_indices[i + 1], a_indices[i + 2]});
    }
    std::ranges::sort(result);
    return result;
}

/// @brief 頂点キャッシュとソフトウェアラスタライズの推定値を同じ条件で記録する
float measure(const char *a_name, std::span<const std::uint32_t> a_indices, const cue::MeshData &a_mesh)
{
    const auto positions = a_mesh.positions();
    const auto cache = meshopt_analyzeVertexCache(a_indices.data(), a_indices.size(), positions.size(), 16, 0, 0);
    const auto pixels = meshopt_analyzeOverdraw(a_indices.data(), a_indices.size(), &positions.front().x,
                                                positions.size(), sizeof(cue::math::float3));
    std::printf("Mesh order %s FIFO16: VS=%u ACMR=%.3f shaded=%u covered=%u overdraw=%.3f\n",
                a_name, cache.vertices_transformed, cache.acmr, pixels.pixels_shaded, pixels.pixels_covered,
                pixels.overdraw);
    return pixels.overdraw;
}
} // namespace

/// @brief 隣り合う半透明区画の順序、範囲エラー、16 / 32 bit の結果と描画負荷を検証する
int main()
{
    using Order = cue::MeshTriangleOrder;
    auto descriptor = cue::tests::layered_triangles();
    const auto original = std::get<std::vector<std::uint32_t>>(descriptor.indices);
    const auto count = static_cast<std::uint32_t>(original.size());
    auto &indices = std::get<std::vector<std::uint32_t>>(descriptor.indices);
    indices.insert(indices.end(), original.begin(), original.end());
    auto result = cue::MeshData::create(std::move(descriptor));
    if (!result.has_value())
    {
        return 1;
    }
    auto mesh = result.take_value();
    if (!mesh.optimize_triangle_order(0, count, Order::Preserve).has_value() ||
        !mesh.optimize_triangle_order(count, count, Order::VertexCache).has_value() ||
        mesh.optimize_triangle_order(1, count, Order::VertexCache).has_value() ||
        mesh.optimize_triangle_order(count, count + 3, Order::Preserve).has_value())
    {
        return 2;
    }
    const auto cache = measure("cache", mesh.indices32().subspan(count), mesh);
    if (!mesh.optimize_triangle_order(count, count, Order::VertexCacheAndOverdraw).has_value() ||
        !std::ranges::equal(mesh.indices32().first(count), original) ||
        triangles(mesh.indices32().subspan(count)) != triangles(original))
    {
        return 3;
    }
    const auto ordered = measure("cache+overdraw", mesh.indices32().subspan(count), mesh);
    if (ordered < 1.0f || ordered >= cache)
    {
        return 4;
    }

    auto narrow = cue::tests::layered_triangles();
    narrow.indices = std::vector<std::uint16_t>(original.begin(), original.end());
    auto compact = cue::MeshData::create(std::move(narrow));
    if (!compact.has_value() || !compact.try_value()->optimize_triangle_order(0, count, Order::VertexCacheAndOverdraw).has_value() ||
        !std::ranges::equal(compact.try_value()->indices16(), mesh.indices32().subspan(count)))
    {
        return 5;
    }
    return 0;
}

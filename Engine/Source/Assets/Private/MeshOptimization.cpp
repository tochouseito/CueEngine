#include <Assets/MeshOptimization.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>
#include <numeric>

#include <meshoptimizer.h>

#include <Assets/MeshData.h>

namespace cue
{
namespace
{
/// @brief 区画のローカル番号で頂点再利用を整え、位置があれば不透明面を手前から描ける順に寄せる
void reorder_local_triangles(std::span<std::uint32_t> a_indices, std::size_t a_vertexCount,
                             std::span<const math::float3> a_positions)
{
    meshopt_optimizeVertexCache(a_indices.data(), a_indices.data(), a_indices.size(), a_vertexCount);
    if (!a_positions.empty())
    {
        // 位置は常に先頭から XYZ の 3 要素。キャッシュ効率に対する最適化の許容係数を 5 % に抑える
        constexpr float k_cacheThreshold = 1.05f;
        meshopt_optimizeOverdraw(a_indices.data(), a_indices.data(), a_indices.size(), &a_positions.front().x,
                                 a_vertexCount, sizeof(math::float3), k_cacheThreshold);
    }
}

/// @brief 検証済みの 1 区画を扱う。Sparse な参照でも作業領域を区画の大きさに抑える
void reorder_triangles(std::span<std::uint32_t> a_indices, std::span<const math::float3> a_positions)
{
    if (a_indices.size() < 12 || a_indices.size() % 3 != 0)
    {
        return;
    }
    // 多数の Material 範囲を持つ Model で、各範囲が Part 全体の頂点用作業領域を持たないようにする
    const auto limits = std::ranges::minmax_element(a_indices);
    const auto first = *limits.min;
    const auto vertexCount = std::uint64_t(*limits.max) - first + 1;
    if (vertexCount > a_indices.size() * 4ull)
    {
        // 疎な LOD 区画は参照頂点だけを一時的な連番にし、全頂点の作業領域を確保しない
        std::vector<std::uint32_t> vertices(a_indices.begin(), a_indices.end());
        std::ranges::sort(vertices);
        const auto duplicates = std::ranges::unique(vertices);
        vertices.erase(duplicates.begin(), duplicates.end());

        std::vector<std::uint32_t> local;
        local.reserve(a_indices.size());
        for (const auto index : a_indices)
        {
            const auto vertex = std::ranges::lower_bound(vertices, index);
            local.push_back(static_cast<std::uint32_t>(vertex - vertices.begin()));
        }
        std::vector<math::float3> localPositions;
        if (!a_positions.empty())
        {
            localPositions.reserve(vertices.size());
            for (const auto vertex : vertices)
            {
                localPositions.push_back(a_positions[vertex]);
            }
        }
        reorder_local_triangles(local, vertices.size(), localPositions);
        for (std::size_t index = 0; index < local.size(); ++index)
        {
            a_indices[index] = vertices[local[index]];
        }
        return;
    }
    if (first == 0)
    {
        reorder_local_triangles(a_indices, static_cast<std::size_t>(vertexCount), a_positions);
        return;
    }
    std::vector<std::uint32_t> local;
    local.reserve(a_indices.size());
    for (const auto index : a_indices)
    {
        local.push_back(index - first);
    }
    reorder_local_triangles(local, static_cast<std::size_t>(vertexCount),
                            a_positions.empty() ? a_positions : a_positions.subspan(first));
    for (std::size_t index = 0; index < local.size(); ++index)
    {
        a_indices[index] = local[index] + first;
    }
}

} // namespace

void optimize_mesh_vertex_cache(std::span<std::uint32_t> a_indices)
{
    reorder_triangles(a_indices, {});
}

Result<void> MeshData::optimize_triangle_order(std::uint32_t a_firstIndex, std::uint32_t a_indexCount,
                                               MeshTriangleOrder a_order)
{
    if (a_firstIndex % 3 != 0 || a_firstIndex > index_count() || a_indexCount == 0 || a_indexCount % 3 != 0 ||
        a_indexCount > index_count() - a_firstIndex ||
        (a_order != MeshTriangleOrder::Preserve && a_order != MeshTriangleOrder::VertexCache &&
         a_order != MeshTriangleOrder::VertexCacheAndOverdraw))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshData.triangle_order"});
    }
    if (a_order == MeshTriangleOrder::Preserve || a_indexCount < 12)
    {
        return Result<void>::success();
    }
    try
    {
        // 入力が 16 bit のときも最適化は 32 bit で行い、すべて成功してから対象範囲だけを更新する
        std::visit([&](auto &a_indices)
        {
            auto section = std::span(a_indices).subspan(a_firstIndex, a_indexCount);
            std::vector<std::uint32_t> ordered(section.begin(), section.end());
            reorder_triangles(ordered, a_order == MeshTriangleOrder::VertexCacheAndOverdraw
                ? positions() : std::span<const math::float3>{});
            for (std::size_t i = 0; i < section.size(); ++i)
            {
                section[i] = static_cast<typename decltype(section)::value_type>(ordered[i]);
            }
        }, m_descriptor.indices);
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshData.triangle_order.allocation"});
    }
}

namespace
{
static_assert(sizeof(math::float2) == 2 * sizeof(float));
static_assert(sizeof(math::float3) == 3 * sizeof(float));

/// @brief 属性が完全一致する頂点群を一度だけ求め、LOD 区画内の参照を統合する
class LodVertexWeld final
{
  public:
    /// @brief 属性の全成分を比較し、同じ頂点群へ対応付ける
    explicit LodVertexWeld(const MeshData &a_mesh, ModelLodVertexWeld a_mode)
    {
        const auto positions = a_mesh.positions();
        const auto normals = a_mesh.normals();
        const auto uv = a_mesh.uv0();
        std::array<meshopt_Stream, 3> streams{{{positions.data(), sizeof(math::float3), sizeof(math::float3)}}};
        std::size_t streamCount = 1;
        if (a_mode == ModelLodVertexWeld::ExactAttributes && !normals.empty())
        {
            streams[streamCount++] = {normals.data(), sizeof(math::float3), sizeof(math::float3)};
        }
        if (a_mode == ModelLodVertexWeld::ExactAttributes && !uv.empty())
        {
            streams[streamCount++] = {uv.data(), sizeof(math::float2), sizeof(math::float2)};
        }

        const auto vertexCount = positions.size();
        std::vector<std::uint32_t> groups(vertexCount);
        std::vector<std::uint32_t> remapIndices;
        const auto remainder = vertexCount % 3;
        if (remainder != 0)
        {
            // meshoptimizer は頂点統合でも Index 数に 3 の倍数を要求するため、作業用の Index 列だけを埋める
            remapIndices.resize(vertexCount + (3 - remainder), std::uint32_t{0});
            std::iota(remapIndices.begin(), remapIndices.begin() + vertexCount, std::uint32_t{0});
        }
        const auto uniqueCount = meshopt_generateVertexRemapMulti(groups.data(),
            remapIndices.empty() ? nullptr : remapIndices.data(),
            remapIndices.empty() ? vertexCount : remapIndices.size(), vertexCount, streams.data(), streamCount);
        if (uniqueCount < vertexCount)
        {
            m_groups = std::move(groups);
            m_representatives.resize(uniqueCount, k_unusedVertex);
        }
    }

    /// @brief 三角形の順序を保ち、区画・LOD 内で最初に参照した頂点を代表にする
    void remap(std::span<std::uint32_t> a_indices) noexcept
    {
        if (m_groups.empty())
        {
            return;
        }
        for (auto &index : a_indices)
        {
            auto &representative = m_representatives[m_groups[index]];
            if (representative == k_unusedVertex)
            {
                representative = index;
            }
            index = representative;
        }
        // この範囲で使った頂点群だけを戻し、次の区画の代表から切り離す
        for (const auto index : a_indices)
        {
            m_representatives[m_groups[index]] = k_unusedVertex;
        }
    }

  private:
    static constexpr auto k_unusedVertex = (std::numeric_limits<std::uint32_t>::max)();
    std::vector<std::uint32_t> m_groups;
    std::vector<std::uint32_t> m_representatives;
};

/// @brief 全頂点を包む AABB の球を倍精度で求め、退化した Triangle の頂点も含める
[[nodiscard]] MeshBoundingSphere meshlet_sphere(std::span<const unsigned int> a_vertices,
    std::span<const unsigned int> a_sourceIndices, std::span<const math::float3> a_positions) noexcept
{
    const auto &first = a_positions[a_sourceIndices[a_vertices.front()]];
    math::double3 minimum{first.x, first.y, first.z};
    auto maximum = minimum;
    for (const auto vertex : a_vertices)
    {
        const auto &position = a_positions[a_sourceIndices[vertex]];
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            minimum[axis] = (std::min)(minimum[axis], static_cast<double>(position[axis]));
            maximum[axis] = (std::max)(maximum[axis], static_cast<double>(position[axis]));
        }
    }
    const auto halfSize = (maximum - minimum) * 0.5;
    return {minimum + halfSize,
            std::sqrt(halfSize.x * halfSize.x + halfSize.y * halfSize.y + halfSize.z * halfSize.z)};
}

/// @brief Float に丸めた中心でも元の頂点を包むよう、中心のずれを半径に加える
[[nodiscard]] MeshletCullSphere pack_meshlet_sphere(const MeshBoundingSphere &a_sphere) noexcept
{
    MeshletCullSphere packed;
    math::double3 displacement{};
    for (std::size_t axis = 0; axis < packed.center.size(); ++axis)
    {
        const auto coordinate = static_cast<float>(a_sphere.center[axis]);
        // GPU の算術が非正規化数を 0 にする場合も、中心と半径で同じ座標を使う
        packed.center[axis] = std::abs(coordinate) < std::numeric_limits<float>::min() ? 0.0f : coordinate;
        displacement[axis] = a_sphere.center[axis] - static_cast<double>(packed.center[axis]);
    }
    const auto radius = a_sphere.radius + math::length(displacement);
    if (std::isfinite(radius) && radius < (std::numeric_limits<float>::max)())
    {
        const auto roundedOut = std::nextafter(static_cast<float>(radius), std::numeric_limits<float>::infinity());
        if (std::isfinite(roundedOut))
        {
            packed.radius = (std::max)(roundedOut, std::numeric_limits<float>::min());
        }
    }
    return packed;
}

/// @brief 描画する Triangle の頂点順から幾何法線を取り、Float に格納した軸に合わせてコーンを外側へ広げる
[[nodiscard]] MeshletCullCone meshlet_cone(std::span<const unsigned int> a_vertices,
    std::span<const unsigned char> a_triangles, std::span<const unsigned int> a_sourceIndices,
    std::span<const math::float3> a_positions) noexcept
{
    constexpr double k_tolerance = 32.0 * std::numeric_limits<float>::epsilon();
    constexpr float k_minNormal = std::numeric_limits<float>::min();
    std::array<math::double3, k_meshletMaxVertices> positions;
    for (std::size_t index = 0; index < a_vertices.size(); ++index)
    {
        const auto &position = a_positions[a_sourceIndices[a_vertices[index]]];
        for (const auto coordinate : {position.x, position.y, position.z})
        {
            if (coordinate != 0.0f && std::abs(coordinate) < k_minNormal)
            {
                // GPU の非正規化数処理で Winding が変わる可能性がある
                return {};
            }
        }
        positions[index] = {position.x, position.y, position.z};
    }

    std::array<math::double3, k_meshletMaxTriangles> normals;
    std::size_t normalCount = 0;
    math::double3 sum{};
    for (std::size_t index = 0; index < a_triangles.size(); index += 3)
    {
        const auto &first = positions[a_triangles[index]];
        const auto &second = positions[a_triangles[index + 1]];
        const auto &third = positions[a_triangles[index + 2]];
        if (first == second || first == third || second == third)
        {
            // 同一点を二度使う Triangle は投影後も面積を持たない
            continue;
        }
        const auto edgeA = second - first;
        const auto edgeB = third - first;
        const auto normal = math::cross(edgeA, edgeB);
        // Float 由来の辺は倍精度で長さの二乗とその積を求めても範囲内に収まる
        const auto normalSquared = math::dot(normal, normal);
        const auto threshold = k_tolerance * k_tolerance * math::dot(edgeA, edgeA) * math::dot(edgeB, edgeB);
        if (!(normalSquared > threshold))
        {
            // 異なる三頂点がほぼ一直線なら、投影の丸めで表裏が変わり得る
            return {};
        }
        const auto unitNormal = normal * (1.0 / std::sqrt(normalSquared));
        normals[normalCount++] = unitNormal;
        sum = sum + unitNormal;
    }
    const auto sumLength = math::length(sum);
    if (!(sumLength > k_tolerance * static_cast<double>(normalCount)))
    {
        return {};
    }

    const auto axis = sum * (1.0 / sumLength);
    const std::array packedAxis{static_cast<float>(axis.x), static_cast<float>(axis.y), static_cast<float>(axis.z)};
    math::double3 packedDirection{packedAxis[0], packedAxis[1], packedAxis[2]};
    packedDirection = packedDirection * (1.0 / math::length(packedDirection));
    double cutoff = 0.0;
    for (const auto &normal : std::span(normals).first(normalCount))
    {
        if (math::dot(packedDirection, normal) <= k_tolerance)
        {
            // 半球以上に開くコーンでは確実な背面判定ができない
            return {};
        }
        const auto cross = math::cross(packedDirection, normal);
        cutoff = (std::max)(cutoff, std::sqrt(math::dot(cross, cross)));
    }
    const auto roundedOut = std::nextafter(static_cast<float>(cutoff + k_tolerance), 1.0f);
    return roundedOut < 1.0f ? MeshletCullCone{packedAxis, roundedOut} : MeshletCullCone{};
}

/// @brief 近距離で無理に簡略化しないよう、Section 自身の大きさから生成時の誤差上限を求める
[[nodiscard]] float section_extent(std::span<const std::uint32_t> a_indices,
                                  std::span<const math::float3> a_positions)
{
    auto minimum = a_positions[a_indices.front()];
    auto maximum = minimum;
    for (const auto index : a_indices)
    {
        const auto &position = a_positions[index];
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            minimum[axis] = (std::min)(minimum[axis], position[axis]);
            maximum[axis] = (std::max)(maximum[axis], position[axis]);
        }
    }
    const auto size = maximum - minimum;
    return (std::max)({size.x, size.y, size.z});
}
} // namespace

std::span<const MeshBoundingSphere> MeshletBounds::section(std::size_t a_index) const noexcept
{
    if (sectionOffsets.empty() || a_index >= sectionOffsets.size() - 1)
    {
        return {};
    }
    const auto first = sectionOffsets[a_index];
    return std::span{spheres}.subspan(first, sectionOffsets[a_index + 1] - first);
}

namespace
{
/// @brief 描画区画をまたがず分割し、一時配列が有効な間に区画ごとの結果を渡す
template <typename WriteSection>
[[nodiscard]] Result<void> partition_meshlets(const MeshData &a_mesh, std::span<const MeshIndexRange> a_sections,
    std::stop_token a_stop, bool a_includeSingleMeshlet, std::span<const std::uint32_t> a_appendedIndices,
    WriteSection a_writeSection)
{
    using R = Result<void>;
    const auto positions = a_mesh.positions();
    const auto indexCount = a_mesh.index_count();
    const MeshIndexRange entire{0, indexCount};
    if (a_sections.empty())
    {
        a_sections = std::span(&entire, 1);
    }
    constexpr unsigned int k_unmapped = (std::numeric_limits<unsigned int>::max)();
    const char *const cancelled = a_includeSingleMeshlet ? "MeshletGeometry.cancelled" : "MeshletBounds.cancelled";
    try
    {
        std::vector<unsigned int> remap;
        std::vector<unsigned int> sourceIndices;
        std::vector<unsigned int> indices;
        std::vector<meshopt_Meshlet> meshlets;
        std::vector<unsigned int> vertices;
        std::vector<unsigned char> triangles;
        for (const auto range : a_sections)
        {
            if (a_stop.stop_requested())
            {
                return R::failure({ErrorCategory::InvalidState, cancelled});
            }
            const bool usesAppended = range.firstIndex >= indexCount;
            const auto offset = usesAppended ? range.firstIndex - indexCount : range.firstIndex;
            const auto available = usesAppended ? a_appendedIndices.size() : indexCount;
            if (offset > available || range.indexCount == 0 || range.indexCount % 3 != 0 ||
                range.indexCount > available - offset || positions.empty())
            {
                return R::failure({ErrorCategory::InvalidArgument,
                    a_includeSingleMeshlet ? "MeshletGeometry.range" : "MeshletBounds.range"});
            }
            if (!a_includeSingleMeshlet && range.indexCount <= k_meshletMaxVertices)
            {
                // 一つに収まる区画は既存の区画 Bounds で同じ判定ができる
                auto written = a_writeSection({}, {}, {}, {});
                if (!written.has_value())
                {
                    return written;
                }
                continue;
            }
            remap.resize(positions.size(), k_unmapped);
            indices.clear();
            indices.reserve(range.indexCount);
            const auto remapSection = [&](auto a_source)
            {
                for (const auto index : a_source.subspan(offset, range.indexCount))
                {
                    auto &local = remap[index];
                    if (local == k_unmapped)
                    {
                        local = static_cast<unsigned int>(sourceIndices.size());
                        sourceIndices.push_back(index);
                    }
                    indices.push_back(local);
                }
            };
            // 頂点を区画内の密な番号で処理し、小区画の作業領域を共有 VB 全体まで広げない
            if (usesAppended)
            {
                if (std::ranges::any_of(a_appendedIndices.subspan(offset, range.indexCount),
                                       [&](auto a_index) { return a_index >= positions.size(); }))
                {
                    return R::failure({ErrorCategory::InvalidArgument, "MeshletGeometry.lod_index"});
                }
                remapSection(a_appendedIndices);
            }
            else if (a_mesh.index_format() == MeshIndexFormat::Uint16)
            {
                remapSection(a_mesh.indices16());
            }
            else
            {
                remapSection(a_mesh.indices32());
            }
            meshlets.resize(meshopt_buildMeshletsBound(indices.size(), k_meshletMaxVertices, k_meshletMaxTriangles));
            vertices.resize(indices.size());
            triangles.resize(indices.size());
            // 頂点 Cache 向けに調整済みの Index 順を走査し、頂点を区画内の番号から復元できるようにする
            const auto count = meshopt_buildMeshletsScan(meshlets.data(), vertices.data(), triangles.data(),
                indices.data(), indices.size(), sourceIndices.size(), k_meshletMaxVertices, k_meshletMaxTriangles);
            if (a_stop.stop_requested())
            {
                return R::failure({ErrorCategory::InvalidState, cancelled});
            }

            auto section = std::span<const meshopt_Meshlet>(meshlets).first(count);
            std::size_t clusteredIndexCount = 0;
            for (const auto &meshlet : section)
            {
                clusteredIndexCount += std::size_t(meshlet.triangle_count) * 3;
            }
            if (clusteredIndexCount != indices.size())
            {
                // Bounds では従来の区画全体に戻し、Geometry では未収録の形状を描画対象へ公開しない
                if (a_includeSingleMeshlet)
                {
                    return R::failure({ErrorCategory::InvalidState, "MeshletGeometry.coverage"});
                }
                section = {};
            }
            if (!a_includeSingleMeshlet && count <= 1)
            {
                section = {};
            }
            auto written = a_writeSection(section, vertices, triangles, sourceIndices);
            if (!written.has_value())
            {
                return written;
            }
            for (const auto index : sourceIndices)
            {
                remap[index] = k_unmapped;
            }
            sourceIndices.clear();
        }
        return R::success();
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure,
            a_includeSingleMeshlet ? "MeshletGeometry.allocation" : "MeshletBounds.allocation"});
    }
}
} // namespace

Result<MeshletBounds> build_meshlet_bounds(const MeshData &a_mesh, std::span<const MeshIndexRange> a_sections,
                                          std::stop_token a_stop)
{
    using R = Result<MeshletBounds>;
    MeshletBounds result;
    const auto bounds = partition_meshlets(a_mesh, a_sections, a_stop, false, {},
        [&](std::span<const meshopt_Meshlet> a_meshlets, std::span<const unsigned int> a_vertices,
            std::span<const unsigned char>, std::span<const unsigned int> a_sourceIndices)
        {
            result.sectionOffsets.push_back(result.spheres.size());
            for (const auto &meshlet : a_meshlets)
            {
                const auto local = a_vertices.subspan(meshlet.vertex_offset, meshlet.vertex_count);
                result.spheres.push_back(meshlet_sphere(local, a_sourceIndices, a_mesh.positions()));
            }
            return Result<void>::success();
        });
    if (!bounds.has_value())
    {
        return R::failure(*bounds.try_error());
    }
    try
    {
        result.sectionOffsets.push_back(result.spheres.size());
        return R::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "MeshletBounds.allocation"});
    }
}

Result<MeshletGeometry> build_meshlet_geometry(const MeshData &a_mesh, std::span<const MeshIndexRange> a_sections,
                                               std::stop_token a_stop,
                                               std::span<const std::uint32_t> a_appendedIndices)
{
    using R = Result<MeshletGeometry>;
    MeshletGeometry result;
    const auto geometry = partition_meshlets(a_mesh, a_sections, a_stop, true, a_appendedIndices,
        [&](std::span<const meshopt_Meshlet> a_meshlets, std::span<const unsigned int> a_vertices,
            std::span<const unsigned char> a_triangles, std::span<const unsigned int> a_sourceIndices)
        {
            constexpr auto k_maxOffset = (std::numeric_limits<std::uint32_t>::max)();
            const auto failure = []
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshletGeometry.capacity"});
            };
            if (std::uint64_t(result.meshlets.size()) + a_meshlets.size() > k_maxOffset)
            {
                return failure();
            }
            const auto first = static_cast<std::uint32_t>(result.meshlets.size());
            const auto positions = a_mesh.positions();
            for (const auto &meshlet : a_meshlets)
            {
                if (std::uint64_t(result.vertexIndices.size()) + meshlet.vertex_count > k_maxOffset ||
                    std::uint64_t(result.triangles.size()) + meshlet.triangle_count > k_maxOffset)
                {
                    return failure();
                }
                result.meshlets.push_back({static_cast<std::uint32_t>(result.vertexIndices.size()),
                    static_cast<std::uint32_t>(result.triangles.size()), meshlet.vertex_count, meshlet.triangle_count});
                const auto localVertices = a_vertices.subspan(meshlet.vertex_offset, meshlet.vertex_count);
                result.bounds.push_back(pack_meshlet_sphere(meshlet_sphere(localVertices, a_sourceIndices, positions)));
                const auto triangles = a_triangles.subspan(meshlet.triangle_offset, std::size_t(meshlet.triangle_count) * 3);
                result.cones.push_back(meshlet_cone(localVertices, triangles, a_sourceIndices, positions));
                for (const auto vertex : localVertices)
                {
                    result.vertexIndices.push_back(a_sourceIndices[vertex]);
                }
                for (std::size_t index = 0; index < triangles.size(); index += 3)
                {
                    result.triangles.push_back(std::uint32_t(triangles[index]) |
                        (std::uint32_t(triangles[index + 1]) << 8) | (std::uint32_t(triangles[index + 2]) << 16));
                }
            }
            result.sections.push_back({first, static_cast<std::uint32_t>(a_meshlets.size())});
            return Result<void>::success();
        });
    if (!geometry.has_value())
    {
        return R::failure(*geometry.try_error());
    }
    return R::success(std::move(result));
}

Result<MeshLodIndices> build_mesh_lod_indices(const MeshData &a_mesh, std::span<const MeshIndexRange> a_sections,
                                              std::stop_token a_stop, std::span<const ModelLodLevel> a_levels)
{
    using R = Result<MeshLodIndices>;
    const auto baseCount = a_mesh.index_count();
    if (baseCount == 0 || a_mesh.positions().empty() || !is_valid_model_lod_levels(a_levels))
    {
        return R::failure({ErrorCategory::InvalidArgument, "MeshLod.geometry"});
    }
    const MeshIndexRange entire{0, baseCount};
    if (a_sections.empty())
    {
        a_sections = std::span(&entire, 1);
    }
    try
    {
        MeshLodIndices result;
        result.sections.resize(a_sections.size());
        std::vector<std::uint32_t> expanded;
        std::vector<std::uint32_t> simplified;
        std::vector<std::uint32_t> coarse;
        std::optional<LodVertexWeld> exactWeld;
        std::optional<LodVertexWeld> positionWeld;
        std::vector<std::uint32_t> positionIndices;
        const auto positions = a_mesh.positions();
        const auto normals = a_mesh.normals();
        constexpr std::array<float, 3> k_normalWeights{0.5f, 0.5f, 0.5f};
        constexpr std::array<std::uint32_t, 2> k_trianglesDivisor{2, 5};
        constexpr std::array<float, 2> k_maxRelativeError{0.01f, 0.035f};
        constexpr float k_maxAuthoredRelativeError = 1.0f;
        constexpr auto k_options = meshopt_SimplifyLockBorder | meshopt_SimplifySparse |
                                   meshopt_SimplifyErrorAbsolute;
        const auto isAuthored = !a_levels.empty();
        const auto levelCount = isAuthored ? a_levels.size() : k_trianglesDivisor.size();
        const auto usesPositionWeld = std::ranges::any_of(a_levels, [](const auto &a_level)
        {
            return a_level.vertexWeld == ModelLodVertexWeld::PositionOnly;
        });
        const auto hasWeldOverrides = usesPositionWeld || std::ranges::any_of(a_levels, [](const auto &a_level)
        {
            return a_level.vertexWeld == ModelLodVertexWeld::None;
        });
        for (std::size_t section = 0; section < a_sections.size(); ++section)
        {
            if (a_stop.stop_requested())
            {
                return R::failure({ErrorCategory::InvalidState, "MeshLod.cancelled"});
            }
            const auto range = a_sections[section];
            if (range.firstIndex > baseCount || range.indexCount == 0 || range.indexCount % 3 != 0 ||
                range.indexCount > baseCount - range.firstIndex)
            {
                return R::failure({ErrorCategory::InvalidArgument, "MeshLod.range"});
            }
            if (!isAuthored && range.indexCount < k_meshLodMinimumIndexCount)
            {
                continue;
            }
            std::span<const std::uint32_t> indices;
            if (a_mesh.index_format() == MeshIndexFormat::Uint16)
            {
                const auto source = a_mesh.indices16().subspan(range.firstIndex, range.indexCount);
                expanded.assign(source.begin(), source.end());
                indices = expanded;
            }
            else
            {
                indices = a_mesh.indices32().subspan(range.firstIndex, range.indexCount);
            }
            const auto extent = section_extent(indices, positions);
            if (!std::isfinite(extent) || extent <= 0)
            {
                continue;
            }
            if (usesPositionWeld)
            {
                if (!positionWeld)
                {
                    positionWeld.emplace(a_mesh, ModelLodVertexWeld::PositionOnly);
                }
                positionIndices.assign(indices.begin(), indices.end());
                // 属性の継ぎ目を結ぶ段では先に位置を統合し、簡略化にも同じ接続を渡す
                positionWeld->remap(positionIndices);
                std::size_t written = 0;
                for (std::size_t triangle = 0; triangle < positionIndices.size(); triangle += 3)
                {
                    const auto a = positionIndices[triangle];
                    const auto b = positionIndices[triangle + 1];
                    const auto c = positionIndices[triangle + 2];
                    if (a != b && a != c && b != c)
                    {
                        positionIndices[written++] = a;
                        positionIndices[written++] = b;
                        positionIndices[written++] = c;
                    }
                }
                positionIndices.resize(written);
            }
            simplified.resize(indices.size());
            std::size_t smallerThan = indices.size();
            auto previousWeldMode = ModelLodVertexWeld::None;
            for (std::size_t level = 0; level < levelCount; ++level)
            {
                const auto weldMode = isAuthored ? a_levels[level].vertexWeld : ModelLodVertexWeld::ExactAttributes;
                const bool isPositionOnly = weldMode == ModelLodVertexWeld::PositionOnly;
                const auto source = isPositionOnly ? std::span<const std::uint32_t>(positionIndices) : indices;
                if (source.empty())
                {
                    continue;
                }
                // Border の固定と属性誤差により、異なる Material を跨ぐ穴や Normal の急変を避ける
                const auto target = isAuthored
                    ? (std::max)(std::size_t{1},
                        static_cast<std::size_t>(double(indices.size() / 3) * a_levels[level].triangleRatio)) * 3
                    : indices.size() / (3 * k_trianglesDivisor[level]) * 3;
                float error = 0.0f;
                const float tolerance = extent * (isAuthored ? k_maxAuthoredRelativeError : k_maxRelativeError[level]);
                const auto targetCount = (std::min)(target, source.size());
                auto count = normals.empty() || isPositionOnly
                    ? meshopt_simplify(simplified.data(), source.data(), source.size(), &positions.front().x,
                                       positions.size(), sizeof(math::float3), targetCount, tolerance, k_options, &error)
                    : meshopt_simplifyWithAttributes(simplified.data(), source.data(), source.size(),
                        &positions.front().x, positions.size(), sizeof(math::float3), &normals.front().x,
                        sizeof(math::float3), k_normalWeights.data(), k_normalWeights.size(), nullptr, targetCount,
                        tolerance, k_options, &error);
                auto output = std::span(simplified);
                if (isAuthored && range.indexCount == baseCount && count > target)
                {
                    // モデル全体なら他区画との境界がないため、厳しい比率を指定したときだけ近似を許す
                    coarse.resize(indices.size());
                    float relativeError = 0.0f;
                    const auto reduced = meshopt_simplifySloppy(coarse.data(), source.data(), source.size(),
                        &positions.front().x, positions.size(), sizeof(math::float3), nullptr,
                        target, k_maxAuthoredRelativeError, &relativeError);
                    if (reduced >= 3 && reduced < count)
                    {
                        count = reduced;
                        output = coarse;
                        error = relativeError * extent;
                    }
                }
                if (a_stop.stop_requested())
                {
                    return R::failure({ErrorCategory::InvalidState, "MeshLod.cancelled"});
                }
                // 境界を固定して減らせない段でも、指定された統合方法へ切り替えられるようにする
                const bool switchesWeldMode = hasWeldOverrides && weldMode != previousWeldMode;
                if (count == 0 || count > smallerThan || (count == smallerThan && !switchesWeldMode) ||
                    (!isAuthored && count + indices.size() / 16 > smallerThan) ||
                    !std::isfinite(error) || error < 0.0f)
                {
                    continue;
                }
                const auto first = std::uint64_t(baseCount) + result.appendedIndices.size();
                const auto maxIndexCount = (std::numeric_limits<std::uint32_t>::max)() /
                    (a_mesh.index_format() == MeshIndexFormat::Uint16 ? 2u : 4u);
                if (first + count > maxIndexCount)
                {
                    return R::success(std::move(result));
                }
                auto levelIndices = output.first(count);
                // 半透明 Pass は元の区画をそのまま使う。LOD は不透明 Pass 専用のため段ごとに最適化する
                reorder_triangles(levelIndices, positions);
                // 完全一致は並べ替えの後に適用し、同一深度の Triangle の描画順を維持する
                if (weldMode == ModelLodVertexWeld::ExactAttributes)
                {
                    if (!exactWeld)
                    {
                        exactWeld.emplace(a_mesh, ModelLodVertexWeld::ExactAttributes);
                    }
                    exactWeld->remap(levelIndices);
                }
                result.appendedIndices.insert(result.appendedIndices.end(), levelIndices.begin(), levelIndices.end());
                result.sections[section][level] = {
                    {static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(count)}, error,
                    isAuthored ? a_levels[level].switchDistanceMeters : 0.0f};
                smallerThan = count;
                previousWeldMode = weldMode;
            }
        }
        return R::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "MeshLod.allocation"});
    }
}
Result<PackedMeshLods> build_packed_mesh_lods(const MeshData &a_mesh, std::span<const MeshIndexRange> a_sections,
    std::stop_token a_stop, std::span<const ModelLodLevel> a_levels)
{
    using R = Result<PackedMeshLods>;
    auto generated = build_mesh_lod_indices(a_mesh, a_sections, a_stop, a_levels);
    if (!generated.has_value())
    {
        return R::failure(std::move(*generated.try_error()));
    }
    auto lod = generated.take_value();
    if (lod.appendedIndices.empty())
    {
        return R::success(PackedMeshLods{{}, std::move(lod.sections)});
    }
    try
    {
        constexpr auto k_unusedVertex = (std::numeric_limits<std::uint32_t>::max)();
        std::vector<std::uint32_t> sourceVertices(a_mesh.positions().size());
        std::iota(sourceVertices.begin(), sourceVertices.end(), std::uint32_t{0});
        std::vector<std::uint32_t> packedVertex(sourceVertices.size(), k_unusedVertex);
        std::vector<std::uint32_t> indices;
        indices.reserve(std::size_t(a_mesh.index_count()) + lod.appendedIndices.size());
        // LOD0 は元の頂点番号と Index 位置を使い、GPU 転送では LOD 区画を続けて一つの Mesh に置く
        if (a_mesh.index_format() == MeshIndexFormat::Uint16)
        {
            const auto source = a_mesh.indices16();
            indices.insert(indices.end(), source.begin(), source.end());
        }
        else
        {
            const auto source = a_mesh.indices32();
            indices.insert(indices.end(), source.begin(), source.end());
        }
        for (const auto &section : lod.sections)
        {
            for (const auto &level : section)
            {
                const auto range = level.indices;
                if (range.indexCount == 0)
                {
                    continue;
                }
                if (a_stop.stop_requested())
                {
                    return R::failure({ErrorCategory::InvalidState, "MeshLod.cancelled"});
                }
                const auto oldIndices = std::span(lod.appendedIndices).subspan(
                    range.firstIndex - a_mesh.index_count(), range.indexCount);
                for (const auto index : oldIndices)
                {
                    auto &packed = packedVertex[index];
                    if (packed == k_unusedVertex)
                    {
                        if (sourceVertices.size() >= k_unusedVertex)
                        {
                            return R::failure({ErrorCategory::PlatformFailure, "MeshLod.allocation"});
                        }
                        packed = static_cast<std::uint32_t>(sourceVertices.size());
                        sourceVertices.push_back(index);
                    }
                    indices.push_back(packed);
                }
                // 各 LOD 区画は固有の連続範囲を使う。次の区画がこの頂点を借りることはない
                for (const auto index : oldIndices)
                {
                    packedVertex[index] = k_unusedVertex;
                }
            }
        }
        auto mesh = a_mesh.remap_vertices(sourceVertices, std::move(indices), a_stop);
        if (!mesh.has_value())
        {
            auto error = std::move(*mesh.try_error());
            if (error.operation == "MeshData.remap_vertices.allocation")
            {
                error.operation = "MeshLod.allocation";
            }
            return R::failure(std::move(error));
        }
        return R::success(PackedMeshLods{mesh.take_value(), std::move(lod.sections)});
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "MeshLod.allocation"});
    }
}
} // namespace cue

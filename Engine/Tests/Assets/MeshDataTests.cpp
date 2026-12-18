#include <Assets/BuiltinMesh.h>
#include <Assets/MeshOptimization.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>

#define REQUIRE(a_condition)                                                                                           \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(a_condition))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "MeshData test line %d\n", __LINE__);                                                 \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

/// @brief 境界入力の検証用に最小 TriangleList を作る
cue::MeshDescriptor triangle()
{
    cue::MeshDescriptor descriptor;
    descriptor.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    descriptor.indices = std::vector<std::uint16_t>{0, 1, 2};
    return descriptor;
}

/// @brief 別 Material の格子を簡略化し、元と同じ頂点列と描画区画を使うことを確認する
int test_mesh_optimization()
{
    constexpr std::uint16_t k_size = 16;
    constexpr std::uint16_t k_vertexCount = (k_size + 1) * (k_size + 1);
    constexpr std::uint32_t k_indexCount = k_size * k_size * 6;
    cue::MeshDescriptor descriptor;
    std::vector<std::uint32_t> indices;
    std::array<cue::MeshIndexRange, 2> ranges{};
    for (std::uint16_t section = 0; section < 2; ++section)
    {
        for (std::uint16_t y = 0; y <= k_size; ++y)
        {
            for (std::uint16_t x = 0; x <= k_size; ++x)
            {
                descriptor.positions.emplace_back(float(x + 2 * k_size * section), float(y), 0.0f);
                descriptor.normals.emplace_back(0.0f, 0.0f, 1.0f);
            }
        }
        ranges[section] = {static_cast<std::uint32_t>(indices.size()), k_indexCount};
        for (std::uint16_t y = 0; y < k_size; ++y)
        {
            for (std::uint16_t x = 0; x < k_size; ++x)
            {
                const auto a = std::uint32_t(section * k_vertexCount + y * (k_size + 1) + x);
                const auto b = a + 1;
                const auto c = a + k_size + 1;
                const auto d = c + 1;
                indices.insert(indices.end(), {a, b, d, a, d, c});
            }
        }
    }
    const auto original = indices;
    cue::optimize_mesh_vertex_cache(std::span(indices).first(k_indexCount));
    REQUIRE(std::ranges::equal(std::span(indices).subspan(k_indexCount), std::span(original).subspan(k_indexCount)));
    const auto triangles = [](std::span<const std::uint32_t> a_indices)
    {
        std::vector<std::array<std::uint32_t, 3>> result;
        for (std::size_t index = 0; index < a_indices.size(); index += 3)
        {
            result.push_back({a_indices[index], a_indices[index + 1], a_indices[index + 2]});
        }
        std::ranges::sort(result);
        return result;
    };
    REQUIRE(triangles(indices) == triangles(original));
    // 離れた頂点を参照する区画でも、連続した頂点番号の区画と同じ並べ替えを行う
    constexpr std::uint32_t k_sparseStride = 64;
    constexpr auto k_firstSparseIndex = (std::numeric_limits<std::uint32_t>::max)() -
        (k_vertexCount - 1) * k_sparseStride;
    std::vector sparseIndices(original.begin(), original.begin() + k_indexCount);
    for (auto &index : sparseIndices)
    {
        index = k_firstSparseIndex + index * k_sparseStride;
    }
    REQUIRE(!std::ranges::equal(std::span(indices).first(k_indexCount), std::span(original).first(k_indexCount)));
    cue::optimize_mesh_vertex_cache(sparseIndices);
    REQUIRE(std::ranges::equal(
        std::span(indices).first(k_indexCount), sparseIndices,
        [](std::uint32_t a_dense, std::uint32_t a_sparse)
        {
            return a_sparse == k_firstSparseIndex + a_dense * k_sparseStride;
        }));
    std::vector<std::uint16_t> compact;
    compact.reserve(indices.size());
    for (const auto index : indices)
    {
        compact.push_back(static_cast<std::uint16_t>(index));
    }
    descriptor.indices = std::move(compact);
    const auto mesh = cue::MeshData::create(std::move(descriptor));
    REQUIRE(mesh.has_value());
    const auto bounds = cue::build_meshlet_bounds(*mesh.try_value(), ranges);
    REQUIRE(bounds.has_value());
    REQUIRE(bounds.try_value()->section(0).size() > 1 && bounds.try_value()->section(1).size() > 1);
    REQUIRE(bounds.try_value()->section(ranges.size()).empty());
    const auto geometryResult = cue::build_meshlet_geometry(*mesh.try_value(), ranges);
    REQUIRE(geometryResult.has_value());
    const auto &geometry = *geometryResult.try_value();
    REQUIRE(geometry.sections.size() == ranges.size());
    REQUIRE(geometry.bounds.size() == geometry.meshlets.size());
    REQUIRE(geometry.cones.size() == geometry.meshlets.size());
    for (std::size_t section = 0; section < ranges.size(); ++section)
    {
        const auto spheres = bounds.try_value()->section(section);
        const auto source = mesh.try_value()->indices16().subspan(ranges[section].firstIndex, k_indexCount);
        const auto range = geometry.sections[section];
        REQUIRE(range.meshletCount == spheres.size());
        REQUIRE(range.firstMeshlet + range.meshletCount <= geometry.meshlets.size());
        std::vector<std::uint32_t> reconstructed;
        for (std::uint32_t offset = 0; offset < range.meshletCount; ++offset)
        {
            const auto meshletIndex = range.firstMeshlet + offset;
            const auto &meshlet = geometry.meshlets[meshletIndex];
            const auto &sphere = geometry.bounds[meshletIndex];
            const auto &cone = geometry.cones[meshletIndex];
            REQUIRE(sphere.radius >= 0.0f && std::isfinite(sphere.radius));
            REQUIRE(cone.axis[2] > 0.999f && cone.cutoff < 0.001f);
            REQUIRE(meshlet.vertexCount > 0 && meshlet.vertexCount <= cue::k_meshletMaxVertices);
            REQUIRE(meshlet.triangleCount > 0 && meshlet.triangleCount <= cue::k_meshletMaxTriangles);
            REQUIRE(meshlet.vertexOffset + meshlet.vertexCount <= geometry.vertexIndices.size());
            REQUIRE(meshlet.triangleOffset + meshlet.triangleCount <= geometry.triangles.size());
            for (const auto index : std::span(geometry.vertexIndices).subspan(meshlet.vertexOffset, meshlet.vertexCount))
            {
                const auto &position = mesh.try_value()->positions()[index];
                const cue::math::double3 delta{double(position.x) - sphere.center[0],
                                               double(position.y) - sphere.center[1],
                                               double(position.z) - sphere.center[2]};
                REQUIRE(cue::math::length(delta) <= double(sphere.radius));
            }
            for (const auto packed : std::span(geometry.triangles).subspan(meshlet.triangleOffset, meshlet.triangleCount))
            {
                for (std::uint32_t shift = 0; shift < 24; shift += 8)
                {
                    const auto local = (packed >> shift) & 0xffu;
                    REQUIRE(local < meshlet.vertexCount);
                    reconstructed.push_back(geometry.vertexIndices[meshlet.vertexOffset + local]);
                }
            }
        }
        const std::vector<std::uint32_t> expected(source.begin(), source.end());
        REQUIRE(triangles(reconstructed) == triangles(expected));
        for (const auto index : source)
        {
            const auto &position = mesh.try_value()->positions()[index];
            REQUIRE(std::ranges::any_of(spheres, [&](const cue::MeshBoundingSphere &a_sphere)
            {
                const cue::math::double3 delta{position.x - a_sphere.center.x, position.y - a_sphere.center.y,
                                               position.z - a_sphere.center.z};
                return cue::math::length(delta) <= a_sphere.radius + 1e-9;
            }));
        }
    }
    const auto lod = cue::build_mesh_lod_indices(*mesh.try_value(), ranges);
    REQUIRE(lod.has_value() && lod.try_value()->sections.size() == ranges.size());
    for (std::uint32_t section = 0; section < ranges.size(); ++section)
    {
        const auto &level = lod.try_value()->sections[section][0];
        REQUIRE(level.indices.indexCount > 0 && level.indices.indexCount < k_indexCount);
        REQUIRE(level.indices.firstIndex >= mesh.try_value()->index_count());
        const auto offset = level.indices.firstIndex - mesh.try_value()->index_count();
        const auto selected = std::span(lod.try_value()->appendedIndices).subspan(offset, level.indices.indexCount);
        REQUIRE(std::ranges::all_of(selected, [section](auto a_index)
        {
            return a_index >= section * k_vertexCount && a_index < (section + 1) * k_vertexCount;
        }));
    }
    // 明示した二段の距離を保存し、同じ簡略化 Index 列から Mesh Shader の出力を復元する
    constexpr std::array levels{cue::ModelLodLevel{5.0f, 0.5f}, cue::ModelLodLevel{12.0f, 0.25f}};
    const auto authored = cue::build_mesh_lod_indices(*mesh.try_value(), ranges, {}, levels);
    REQUIRE(authored.has_value());
    const auto &explicitLevels = authored.try_value()->sections[0];
    REQUIRE(explicitLevels[0].switchDistanceMeters == levels[0].switchDistanceMeters);
    REQUIRE(explicitLevels[1].switchDistanceMeters == levels[1].switchDistanceMeters);
    REQUIRE(explicitLevels[1].indices.indexCount > 0);
    REQUIRE(explicitLevels[1].indices.indexCount < explicitLevels[0].indices.indexCount);
    const std::array authoredRanges{ranges[0], explicitLevels[1].indices};
    const auto authoredGeometry = cue::build_meshlet_geometry(
        *mesh.try_value(), authoredRanges, {}, authored.try_value()->appendedIndices);
    REQUIRE(authoredGeometry.has_value());
    REQUIRE(authoredGeometry.try_value()->triangles.size() ==
            ranges[0].indexCount / 3 + explicitLevels[1].indices.indexCount / 3);
    REQUIRE(!cue::build_meshlet_geometry(*mesh.try_value(), authoredRanges).has_value());

    std::stop_source stop;
    stop.request_stop();
    REQUIRE(!cue::build_meshlet_bounds(*mesh.try_value(), ranges, stop.get_token()).has_value());
    REQUIRE(!cue::build_meshlet_geometry(*mesh.try_value(), ranges, stop.get_token()).has_value());
    REQUIRE(!cue::build_mesh_lod_indices(*mesh.try_value(), ranges, stop.get_token()).has_value());
    return 0;
}

/// @brief LOD 区画の統合で法線・UV の境界と区画の独立性を維持する
int test_lod_vertex_weld()
{
    constexpr std::uint32_t k_gridSize = 8;
    constexpr std::array<cue::math::float2, 8> k_triangleEnds{
        {{-4, 0}, {-2, 3}, {-1, 4}, {1, 4}, {2, 3}, {4, 0}, {1, -4}, {-1, -4}}};
    cue::MeshDescriptor descriptor;
    std::vector<std::uint32_t> indices;
    std::array<cue::MeshIndexRange, 2> ranges{};
    const auto appendVertex = [&](cue::math::float3 a_position, cue::math::float3 a_normal, cue::math::float2 a_uv)
    {
        descriptor.positions.push_back(a_position);
        descriptor.normals.push_back(a_normal);
        descriptor.uv0.push_back(a_uv);
    };
    for (auto &range : ranges)
    {
        range.firstIndex = static_cast<std::uint32_t>(indices.size());
        // 開いた境界に同じ位置の頂点を置き、簡略化後も属性の違いを調べる
        for (std::size_t face = 0; face < k_triangleEnds.size() / 2; ++face)
        {
            const auto first = static_cast<std::uint32_t>(descriptor.positions.size());
            const auto normal = face == 2 ? cue::math::float3{0, 1, 0} : cue::math::float3{0, 0, 1};
            appendVertex({0, 0, 0}, normal, {face == 3 ? 1.0f : 0.0f, 0});
            for (const auto point : std::span(k_triangleEnds).subspan(face * 2, 2))
            {
                appendVertex({point.x, point.y, 0}, {0, 0, 1}, {});
            }
            indices.insert(indices.end(), {first, first + 1, first + 2});
        }

        const auto gridStart = static_cast<std::uint32_t>(descriptor.positions.size());
        for (std::uint32_t y = 0; y <= k_gridSize; ++y)
        {
            for (std::uint32_t x = 0; x <= k_gridSize; ++x)
            {
                appendVertex({10.0f + float(x), float(y), 0}, {0, 0, 1}, {});
            }
        }
        for (std::uint32_t y = 0; y < k_gridSize; ++y)
        {
            for (std::uint32_t x = 0; x < k_gridSize; ++x)
            {
                const auto a = gridStart + y * (k_gridSize + 1) + x;
                const auto b = a + 1;
                const auto c = a + k_gridSize + 1;
                const auto d = c + 1;
                indices.insert(indices.end(), {a, b, d, a, d, c});
            }
        }
        range.indexCount = static_cast<std::uint32_t>(indices.size()) - range.firstIndex;
    }
    // 既存の 16 bit 範囲の直後へ LOD 頂点を置くと 32 bit へ昇格する
    constexpr auto k_baseVertices = std::size_t{1} << 16;
    descriptor.positions.resize(k_baseVertices);
    descriptor.normals.resize(k_baseVertices, {0, 0, 1});
    descriptor.uv0.resize(k_baseVertices);
    descriptor.indices = std::vector<std::uint16_t>(indices.begin(), indices.end());
    const auto mesh = cue::MeshData::create(std::move(descriptor));
    REQUIRE(mesh.has_value());
    const auto &source = *mesh.try_value();
    constexpr std::array settings{
        cue::ModelLodLevel{3.0f, 0.75f, cue::ModelLodVertexWeld::None},
        cue::ModelLodLevel{6.0f, 0.5f, cue::ModelLodVertexWeld::ExactAttributes},
        cue::ModelLodLevel{12.0f, 0.25f, cue::ModelLodVertexWeld::PositionOnly}};
    const auto lod = cue::build_mesh_lod_indices(source, ranges, {}, settings);
    const auto packed = cue::build_packed_mesh_lods(source, ranges, {}, settings);
    REQUIRE(lod.has_value() && packed.has_value() && packed.try_value()->packedMesh.has_value());
    const auto &geometry = *packed.try_value()->packedMesh;
    REQUIRE(geometry.index_format() == cue::MeshIndexFormat::Uint32);
    REQUIRE(geometry.index_count() == source.index_count() + lod.try_value()->appendedIndices.size());
    REQUIRE(std::ranges::equal(geometry.indices32().first(source.index_count()), source.indices16()));
    auto nextVertex = k_baseVertices;
    constexpr std::array<std::size_t, settings.size()> k_centerCount{4, 3, 1};
    for (std::size_t section = 0; section < ranges.size(); ++section)
    {
        const auto &base = ranges[section];
        const auto original = source.indices16().subspan(base.firstIndex, base.indexCount);
        for (std::size_t level = 0; level < settings.size(); ++level)
        {
            const auto range = lod.try_value()->sections[section][level].indices;
            REQUIRE(range.indexCount > 0 && range.firstIndex >= source.index_count());
            const auto generated = std::span(lod.try_value()->appendedIndices).subspan(
                range.firstIndex - source.index_count(), range.indexCount);
            const auto compact = geometry.indices32().subspan(range.firstIndex, range.indexCount);
            std::vector<std::uint32_t> centerIds;
            for (std::size_t item = 0; item < generated.size(); ++item)
            {
                const auto index = generated[item];
                const auto relocated = compact[item];
                REQUIRE(std::ranges::find(original, index) != original.end());
                REQUIRE(relocated >= nextVertex);
                REQUIRE(geometry.positions()[relocated] == source.positions()[index]);
                REQUIRE(geometry.normals()[relocated] == source.normals()[index]);
                REQUIRE(geometry.uv0()[relocated] == source.uv0()[index]);
                if (source.positions()[index] == cue::math::float3{})
                {
                    centerIds.push_back(index);
                }
            }
            REQUIRE(centerIds.size() == 4);
            std::ranges::sort(centerIds);
            const auto duplicates = std::ranges::unique(centerIds);
            centerIds.erase(duplicates.begin(), duplicates.end());
            REQUIRE(centerIds.size() == k_centerCount[level]);

            std::vector<std::uint32_t> used(compact.begin(), compact.end());
            std::ranges::sort(used);
            used.erase(std::ranges::unique(used).begin(), used.end());
            for (const auto index : used)
            {
                REQUIRE(index == nextVertex++);
            }
        }
    }
    REQUIRE(nextVertex == geometry.positions().size());
    // 境界で三角形数を減らせない区画にも、明示した位置統合を適用する
    constexpr std::array seamLevel{cue::ModelLodLevel{3.0f, 0.5f, cue::ModelLodVertexWeld::PositionOnly}};
    constexpr std::array seamSection{cue::MeshIndexRange{0, 12}};
    const auto seam = cue::build_mesh_lod_indices(source, seamSection, {}, seamLevel);
    REQUIRE(seam.has_value() && seam.try_value()->sections.front()[0].indices.indexCount == 12);
    REQUIRE(std::ranges::count(seam.try_value()->appendedIndices, std::uint32_t{0}) == 4);
    return 0;
}

/// @brief 中心の丸めで頂点が境界から漏れず、Float の範囲を超える球は可視扱いにする
int test_meshlet_bound_packing()
{
    auto descriptor = triangle();
    constexpr float k_largeCoordinate = 16777216.0f;
    descriptor.positions = {{k_largeCoordinate, 0, 0}, {k_largeCoordinate + 2.0f, 0, 0}, {k_largeCoordinate, 2, 0}};
    const auto mesh = cue::MeshData::create(std::move(descriptor));
    REQUIRE(mesh.has_value());
    const auto geometry = cue::build_meshlet_geometry(*mesh.try_value());
    REQUIRE(geometry.has_value() && geometry.try_value()->bounds.size() == 1);
    const auto &sphere = geometry.try_value()->bounds.front();
    REQUIRE(sphere.radius >= 0.0f && std::isfinite(sphere.radius));
    for (const auto &position : mesh.try_value()->positions())
    {
        const cue::math::double3 delta{double(position.x) - sphere.center[0],
                                       double(position.y) - sphere.center[1],
                                       double(position.z) - sphere.center[2]};
        REQUIRE(cue::math::length(delta) <= double(sphere.radius));
    }

    descriptor = triangle();
    constexpr float k_maxCoordinate = (std::numeric_limits<float>::max)();
    descriptor.positions = {{-k_maxCoordinate, -k_maxCoordinate, 0},
                            {k_maxCoordinate, -k_maxCoordinate, 0}, {-k_maxCoordinate, k_maxCoordinate, 0}};
    const auto largeMesh = cue::MeshData::create(std::move(descriptor));
    REQUIRE(largeMesh.has_value());
    const auto largeGeometry = cue::build_meshlet_geometry(*largeMesh.try_value());
    REQUIRE(largeGeometry.has_value() && largeGeometry.try_value()->bounds.size() == 1);
    REQUIRE(largeGeometry.try_value()->bounds.front().radius < 0.0f);
    return 0;
}

/// @brief 幾何法線の向きと Float 軸での包含を確認し、反対向きの面や退化形状は判定外にする
int test_meshlet_cones()
{
    const auto build = [](cue::MeshDescriptor a_descriptor) -> cue::Result<cue::MeshletGeometry>
    {
        const auto mesh = cue::MeshData::create(std::move(a_descriptor));
        if (!mesh.has_value())
        {
            return cue::Result<cue::MeshletGeometry>::failure(*mesh.try_error());
        }
        return cue::build_meshlet_geometry(*mesh.try_value());
    };
    auto descriptor = triangle();
    descriptor.normals = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
    const auto planar = build(descriptor);
    REQUIRE(planar.has_value() && planar.try_value()->cones.size() == 1);
    REQUIRE(planar.try_value()->cones.front().axis[2] > 0.999f && planar.try_value()->cones.front().cutoff < 0.001f);
    descriptor.indices = std::vector<std::uint16_t>{0, 2, 1};
    const auto reversed = build(descriptor);
    REQUIRE(reversed.has_value() && reversed.try_value()->cones.size() == 1);
    const auto &reverseCone = reversed.try_value()->cones.front();
    REQUIRE(reverseCone.axis[2] < -0.999f && reverseCone.cutoff < 0.001f);

    descriptor = triangle();
    descriptor.positions.push_back({0, 1, 1});
    descriptor.indices = std::vector<std::uint16_t>{0, 1, 2, 0, 1, 3};
    const auto tilted = build(descriptor);
    REQUIRE(tilted.has_value() && tilted.try_value()->cones.size() == 1);
    const auto &cone = tilted.try_value()->cones.front();
    const auto direction = cue::math::normalize(cue::math::double3{cone.axis[0], cone.axis[1], cone.axis[2]});
    REQUIRE(direction.has_value());
    const auto diagonal = cue::math::normalize(cue::math::double3{0.0, -1.0, 1.0});
    REQUIRE(diagonal.has_value());
    for (const auto &face : {cue::math::double3{0.0, 0.0, 1.0}, *diagonal.try_value()})
    {
        REQUIRE(cue::math::dot(face, *direction.try_value()) > 0.0);
        REQUIRE(cue::math::length(cue::math::cross(face, *direction.try_value())) <= double(cone.cutoff));
    }
    REQUIRE(cone.cutoff < 0.39f);

    descriptor = triangle();
    descriptor.indices = std::vector<std::uint16_t>{0, 1, 2, 0, 1, 2, 0, 2, 1};
    const auto opposing = build(descriptor);
    REQUIRE(opposing.has_value() && opposing.try_value()->cones.size() == 1);
    REQUIRE(opposing.try_value()->cones.front().cutoff >= 1.0f);
    descriptor = triangle();
    descriptor.positions[2] = {2, 0, 0};
    const auto degenerate = build(std::move(descriptor));
    REQUIRE(degenerate.has_value() && degenerate.try_value()->cones.size() == 1);
    REQUIRE(degenerate.try_value()->cones.front().cutoff >= 1.0f);
    return 0;
}

/// @brief Cube の形状・UV Seam・面法線・Winding と入力不正を GPU なしで検証する
int main()
{
    auto cubeResult = cue::create_cube_mesh();
    REQUIRE(cubeResult.has_value());
    auto cube = cubeResult.take_value();
    REQUIRE(cube.positions().size() == 24 && cube.normals().size() == 24 && cube.uv0().size() == 24);
    REQUIRE(cube.index_count() == 36 && cube.index_format() == cue::MeshIndexFormat::Uint16);
    REQUIRE(cube.indices32().empty() && cue::k_cubeMeshId == "cue://engine/mesh/cube");
    for (std::size_t face = 0; face < 6; ++face)
    {
        const auto normal = cube.normals()[face * 4];
        for (std::size_t corner = 0; corner < 4; ++corner)
        {
            const auto vertex = face * 4 + corner;
            REQUIRE(cube.normals()[vertex] == normal);
            const auto position = cube.positions()[vertex];
            REQUIRE(std::abs(position.x) == 0.5f && std::abs(position.y) == 0.5f && std::abs(position.z) == 0.5f);
            REQUIRE(cue::math::dot(position, normal) == 0.5f);
            REQUIRE(cube.uv0()[vertex].x >= 0 && cube.uv0()[vertex].x <= 1 && cube.uv0()[vertex].y >= 0 &&
                    cube.uv0()[vertex].y <= 1);
        }
        for (std::size_t offset = 0; offset < 6; offset += 3)
        {
            const auto first = face * 6 + offset;
            const auto a = cube.positions()[cube.indices16()[first]];
            const auto b = cube.positions()[cube.indices16()[first + 1]];
            const auto c = cube.positions()[cube.indices16()[first + 2]];
            REQUIRE(cue::math::dot(cue::math::cross(b - a, c - a), normal) > 0.0f);
        }
    }
    for (const auto id : cue::k_builtinMeshIds)
    {
        auto primitive = cue::create_builtin_mesh(id);
        REQUIRE(primitive.has_value());
        const auto &mesh = *primitive.try_value();
        REQUIRE(mesh.positions().size() == mesh.normals().size());
        REQUIRE(mesh.positions().size() == mesh.uv0().size());
        REQUIRE(mesh.index_count() > 0);
        const auto indices = mesh.indices16();
        for (std::size_t index = 0; index < indices.size(); index += 3)
        {
            const auto [a, b, c] = std::array{indices[index], indices[index + 1], indices[index + 2]};
            const auto tangent = mesh.positions()[b] - mesh.positions()[a];
            const auto bitangent = mesh.positions()[c] - mesh.positions()[a];
            REQUIRE(cue::math::dot(cue::math::cross(tangent, bitangent), mesh.normals()[a]) > 0.0f);
        }
    }
    auto plain = cue::MeshData::create(triangle());
    REQUIRE(plain.has_value() && plain.try_value()->normals().empty() && plain.try_value()->uv0().empty());
    auto descriptor = triangle();
    descriptor.normals = {{0, 0, 2}, {0, 0, 2}, {0, 0, 2}};
    auto normalized = cue::MeshData::create(std::move(descriptor));
    REQUIRE(normalized.has_value() && normalized.try_value()->normals()[0].z == 1);
    descriptor = triangle();
    descriptor.normals = {{0, 0, 1}};
    REQUIRE(!cue::MeshData::create(std::move(descriptor)).has_value());
    descriptor = triangle();
    descriptor.normals.resize(3);
    REQUIRE(!cue::MeshData::create(std::move(descriptor)).has_value());
    descriptor = triangle();
    descriptor.positions[0].x = std::numeric_limits<float>::infinity();
    REQUIRE(!cue::MeshData::create(std::move(descriptor)).has_value());
    descriptor = triangle();
    descriptor.uv0 = {{0, 0}, {0, 0}, {std::numeric_limits<float>::quiet_NaN(), 0}};
    REQUIRE(!cue::MeshData::create(std::move(descriptor)).has_value());
    descriptor = triangle();
    descriptor.indices = std::vector<std::uint16_t>{0, 1, 3};
    REQUIRE(!cue::MeshData::create(std::move(descriptor)).has_value());
    descriptor = triangle();
    descriptor.indices = std::vector<std::uint16_t>{0, 1};
    REQUIRE(!cue::MeshData::create(std::move(descriptor)).has_value());
    REQUIRE(!cue::MeshData::create({}).has_value());
    descriptor = triangle();
    descriptor.positions.resize(70000);
    descriptor.indices = std::vector<std::uint32_t>{0, 1, 69999};
    auto wide = cue::MeshData::create(std::move(descriptor));
    REQUIRE(wide.has_value() && wide.try_value()->index_format() == cue::MeshIndexFormat::Uint32);
    REQUIRE(wide.try_value()->indices16().empty() && wide.try_value()->indices32()[2] == 69999);
    const auto single = cue::build_meshlet_geometry(*wide.try_value());
    REQUIRE(single.has_value());
    REQUIRE(single.try_value()->sections.size() == 1 && single.try_value()->sections.front().meshletCount == 1);
    REQUIRE(single.try_value()->triangles.size() == 1 && single.try_value()->vertexIndices.size() == 3);
    const auto packed = single.try_value()->triangles.front();
    REQUIRE((packed & 0xffu) < 3 && ((packed >> 8) & 0xffu) < 3 && ((packed >> 16) & 0xffu) < 3);
    REQUIRE(single.try_value()->vertexIndices[packed & 0xffu] == 0);
    REQUIRE(single.try_value()->vertexIndices[(packed >> 8) & 0xffu] == 1);
    REQUIRE(single.try_value()->vertexIndices[(packed >> 16) & 0xffu] == 69999);
    REQUIRE(test_lod_vertex_weld() == 0);
    REQUIRE(test_meshlet_bound_packing() == 0);
    REQUIRE(test_meshlet_cones() == 0);
    return test_mesh_optimization();
}

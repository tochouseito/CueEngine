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
    std::vector<std::uint16_t> compact;
    compact.reserve(indices.size());
    for (const auto index : indices)
    {
        compact.push_back(static_cast<std::uint16_t>(index));
    }
    descriptor.indices = std::move(compact);
    const auto mesh = cue::MeshData::create(std::move(descriptor));
    REQUIRE(mesh.has_value());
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
    std::stop_source stop;
    stop.request_stop();
    REQUIRE(!cue::build_mesh_lod_indices(*mesh.try_value(), ranges, stop.get_token()).has_value());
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
    return test_mesh_optimization();
}

#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include <Assets/MeshData.h>

namespace cue::tests
{
/// @brief 奥の面から手前へ並べる。全ての面を同じ向きにし、遮蔽による差を測る
[[nodiscard]] inline MeshDescriptor layered_triangles()
{
    MeshDescriptor mesh;
    std::vector<std::uint32_t> indices;
    constexpr int k_layers = 8;
    for (int layer = 0; layer < k_layers; ++layer)
    {
        const auto first = static_cast<std::uint32_t>(mesh.positions.size());
        const float z = (static_cast<float>(layer) - 3.5f) * 0.2f;
        mesh.positions.insert(mesh.positions.end(), {{-0.8f, -0.8f, z}, {0.8f, -0.8f, z},
                                                      {0.8f, 0.8f, z}, {-0.8f, 0.8f, z}});
        mesh.normals.insert(mesh.normals.end(), 4, math::float3{0.0f, 0.0f, 1.0f});
        indices.insert(indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
    }
    mesh.uv0.resize(mesh.positions.size());
    mesh.indices = std::move(indices);
    return mesh;
}
} // namespace cue::tests

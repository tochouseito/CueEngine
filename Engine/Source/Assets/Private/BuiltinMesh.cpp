#include <Assets/BuiltinMesh.h>

#include <array>
#include <cmath>
#include <new>
#include <utility>

#include <Math/Scalar.h>

namespace cue
{
namespace
{
struct ProfilePoint final
{
    float radius;
    float height;
    float radialNormal;
    float verticalNormal;
    float v;
};

/// @brief 円周を分割し、UV の継ぎ目・法線境界を共有しない TriangleList を作る
[[nodiscard]] Result<MeshData> revolve(std::span<const ProfilePoint> a_profile)
{
    constexpr std::uint16_t k_slices = 32;
    constexpr std::uint16_t k_stride = k_slices + 1;
    MeshDescriptor mesh;
    mesh.positions.reserve(a_profile.size() * k_stride);
    mesh.normals.reserve(mesh.positions.capacity());
    mesh.uv0.reserve(mesh.positions.capacity());
    auto &indices = std::get<std::vector<std::uint16_t>>(mesh.indices);
    indices.reserve((a_profile.size() - 1) * k_slices * 6);
    for (const auto &point : a_profile)
    {
        for (std::uint16_t slice = 0; slice <= k_slices; ++slice)
        {
            const auto u = static_cast<float>(slice) / k_slices;
            const auto theta = slice == k_slices ? 0.0f : u * 2.0f * math::k_pi<float>;
            const auto x = std::cos(theta);
            const auto z = std::sin(theta);
            mesh.positions.push_back({x * point.radius, point.height, z * point.radius});
            mesh.normals.push_back({x * point.radialNormal, point.verticalNormal, z * point.radialNormal});
            mesh.uv0.push_back({u, point.v});
        }
    }
    for (std::size_t row = 0; row + 1 < a_profile.size(); ++row)
    {
        const auto &first = a_profile[row];
        const auto &second = a_profile[row + 1];
        if (first.radius == second.radius && first.height == second.height)
        {
            continue;
        }
        for (std::uint16_t slice = 0; slice < k_slices; ++slice)
        {
            const auto a = static_cast<std::uint16_t>(row * k_stride + slice);
            const auto b = static_cast<std::uint16_t>(a + 1);
            const auto c = static_cast<std::uint16_t>(a + k_stride);
            const auto d = static_cast<std::uint16_t>(c + 1);
            // 極と Cap 中心では頂点が重なる片方の Triangle を作らない
            if (first.radius > 0.0f)
            {
                indices.insert(indices.end(), {a, c, b});
            }
            if (second.radius > 0.0f)
            {
                indices.insert(indices.end(), {b, c, d});
            }
        }
    }
    return MeshData::create(std::move(mesh));
}
} // namespace

Result<MeshData> create_cube_mesh()
{
    try
    {
        struct Face final
        {
            math::float3 normal;
            math::float3 u;
            math::float3 v;
        };
        // cross(u, v) が面の外側を向くように各面の軸を固定する
        constexpr std::array faces = {Face{{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},  Face{{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}},
                                      Face{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}}, Face{{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
                                      Face{{0, 1, 0}, {1, 0, 0}, {0, 0, -1}}, Face{{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}};
        constexpr std::array<math::float2, 4> uvs = {{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
        MeshDescriptor descriptor;
        descriptor.positions.reserve(24);
        descriptor.normals.reserve(24);
        descriptor.uv0.reserve(24);
        auto &indices = std::get<std::vector<std::uint16_t>>(descriptor.indices);
        indices.reserve(36);
        for (const auto &face : faces)
        {
            const auto base = static_cast<std::uint16_t>(descriptor.positions.size());
            for (const auto uv : uvs)
            {
                descriptor.positions.push_back(face.normal * 0.5f + face.u * (uv.x - 0.5f) + face.v * (uv.y - 0.5f));
                descriptor.normals.push_back(face.normal);
                // 画像の先頭行を面の上側に置くため、面のローカル上方向と V を反転する
                descriptor.uv0.push_back({uv.x, 1.0f - uv.y});
            }
            for (const std::uint16_t index : {0, 1, 2, 0, 2, 3})
                indices.push_back(static_cast<std::uint16_t>(base + index));
        }
        return MeshData::create(std::move(descriptor));
    }
    catch (const std::bad_alloc &)
    {
        return Result<MeshData>::failure({ErrorCategory::PlatformFailure, "BuiltinMesh.cube.allocation"});
    }
}

Result<MeshData> create_builtin_mesh(std::string_view a_assetId)
{
    if (a_assetId == k_cubeMeshId)
    {
        return create_cube_mesh();
    }
    try
    {
        if (a_assetId == k_planeMeshId)
        {
            MeshDescriptor mesh;
            mesh.positions = {{-0.5f, 0, 0.5f}, {0.5f, 0, 0.5f}, {0.5f, 0, -0.5f}, {-0.5f, 0, -0.5f}};
            mesh.normals.assign(4, {0, 1, 0});
            mesh.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
            mesh.indices = std::vector<std::uint16_t>{0, 1, 2, 0, 2, 3};
            return MeshData::create(std::move(mesh));
        }
        if (a_assetId == k_ringMeshId)
        {
            constexpr std::array points{ProfilePoint{0.5f, 0, 0, 1, 0}, ProfilePoint{0.25f, 0, 0, 1, 1}};
            return revolve(points);
        }
        if (a_assetId == k_cylinderMeshId)
        {
            // Cap と外周を個別の法線で生成する
            constexpr std::array points{
                ProfilePoint{0, -0.5f, 0, -1, 0}, ProfilePoint{0.5f, -0.5f, 0, -1, 1},
                ProfilePoint{0.5f, -0.5f, 1, 0, 1}, ProfilePoint{0.5f, 0.5f, 1, 0, 0},
                ProfilePoint{0.5f, 0.5f, 0, 1, 1}, ProfilePoint{0, 0.5f, 0, 1, 0}};
            return revolve(points);
        }
        if (a_assetId == k_sphereMeshId)
        {
            constexpr std::size_t k_stacks = 16;
            std::array<ProfilePoint, k_stacks + 1> points{};
            points.front() = {0, -0.5f, 0, -1, 1};
            points.back() = {0, 0.5f, 0, 1, 0};
            for (std::size_t index = 1; index < k_stacks; ++index)
            {
                const auto v = static_cast<float>(index) / k_stacks;
                const auto angle = (v - 0.5f) * math::k_pi<float>;
                const auto radius = std::cos(angle);
                const auto height = std::sin(angle);
                points[index] = {radius * 0.5f, height * 0.5f, radius, height, 1.0f - v};
            }
            return revolve(points);
        }
        return Result<MeshData>::failure({ErrorCategory::InvalidArgument, "BuiltinMesh.id"});
    }
    catch (const std::bad_alloc &)
    {
        return Result<MeshData>::failure({ErrorCategory::PlatformFailure, "BuiltinMesh.allocation"});
    }
}
} // namespace cue

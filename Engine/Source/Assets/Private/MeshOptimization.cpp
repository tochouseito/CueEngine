#include <Assets/MeshOptimization.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>

#include <meshoptimizer.h>

#include <Assets/MeshData.h>

namespace cue
{
void optimize_mesh_vertex_cache(std::span<std::uint32_t> a_indices)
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
        return;
    }
    if (first == 0)
    {
        meshopt_optimizeVertexCache(a_indices.data(), a_indices.data(), a_indices.size(),
                                    static_cast<std::size_t>(vertexCount));
        return;
    }
    std::vector<std::uint32_t> local;
    local.reserve(a_indices.size());
    for (const auto index : a_indices)
    {
        local.push_back(index - first);
    }
    meshopt_optimizeVertexCache(local.data(), local.data(), local.size(), static_cast<std::size_t>(vertexCount));
    for (std::size_t index = 0; index < local.size(); ++index)
    {
        a_indices[index] = local[index] + first;
    }
}

namespace
{
static_assert(sizeof(math::float3) == 3 * sizeof(float));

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

Result<MeshLodIndices> build_mesh_lod_indices(const MeshData &a_mesh, std::span<const MeshIndexRange> a_sections,
                                              std::stop_token a_stop)
{
    using R = Result<MeshLodIndices>;
    const auto baseCount = a_mesh.index_count();
    if (baseCount == 0 || a_mesh.positions().empty())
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
        const auto positions = a_mesh.positions();
        const auto normals = a_mesh.normals();
        constexpr std::array<float, 3> k_normalWeights{0.5f, 0.5f, 0.5f};
        constexpr std::array<std::uint32_t, 2> k_trianglesDivisor{2, 5};
        constexpr std::array<float, 2> k_maxRelativeError{0.01f, 0.035f};
        constexpr auto k_options = meshopt_SimplifyLockBorder | meshopt_SimplifySparse |
                                   meshopt_SimplifyErrorAbsolute;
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
            if (range.indexCount < k_meshLodMinimumIndexCount)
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
            simplified.resize(indices.size());
            std::size_t smallerThan = indices.size();
            for (std::size_t level = 0; level < k_trianglesDivisor.size(); ++level)
            {
                // Border の固定と属性誤差により、異なる Material を跨ぐ穴や Normal の急変を避ける
                const auto target = indices.size() / (3 * k_trianglesDivisor[level]) * 3;
                float error = 0.0f;
                const float tolerance = extent * k_maxRelativeError[level];
                const auto count = normals.empty()
                    ? meshopt_simplify(simplified.data(), indices.data(), indices.size(), &positions.front().x,
                                       positions.size(), sizeof(math::float3), target, tolerance, k_options, &error)
                    : meshopt_simplifyWithAttributes(simplified.data(), indices.data(), indices.size(),
                        &positions.front().x, positions.size(), sizeof(math::float3), &normals.front().x,
                        sizeof(math::float3), k_normalWeights.data(), k_normalWeights.size(), nullptr, target,
                        tolerance, k_options, &error);
                if (a_stop.stop_requested())
                {
                    return R::failure({ErrorCategory::InvalidState, "MeshLod.cancelled"});
                }
                if (count == 0 || count + indices.size() / 16 > smallerThan ||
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
                auto levelIndices = std::span(simplified).first(count);
                optimize_mesh_vertex_cache(levelIndices);
                result.appendedIndices.insert(result.appendedIndices.end(), levelIndices.begin(), levelIndices.end());
                result.sections[section][level] = {
                    {static_cast<std::uint32_t>(first), static_cast<std::uint32_t>(count)}, error};
                smallerThan = count;
            }
        }
        return R::success(std::move(result));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "MeshLod.allocation"});
    }
}
} // namespace cue

#include <Assets/MeshData.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>

#include <Foundation/Utf8.h>

#include "ModelSkinFormat.h"

namespace cue
{
namespace
{
/// @brief Ozz の名称と Editor 表示に使える有限長の UTF-8 を返す
bool is_skin_name(std::string_view a_name) noexcept
{
    return !a_name.empty() && a_name.size() <= detail::k_maxSkinNameBytes && is_valid_utf8_text(a_name) &&
           std::ranges::none_of(a_name, [](unsigned char a_character) { return a_character < 32 || a_character == 127; });
}

/// @brief Clip で扱う浮動小数点回転が単位 Quaternion であることを検証する
bool is_unit_rotation(const math::floatQuaternion &a_rotation) noexcept
{
    return std::abs(math::dot(a_rotation, a_rotation) - 1.0f) <= 1e-3f;
}

/// @brief 軌跡は Clip 内で昇順。欠けた箇所は Bind Pose の属性を使うため空も許可する
template<typename T>
bool valid_animation_keys(const std::vector<AnimationKey<T>> &a_keys, float a_duration) noexcept
{
    float previous = -1.0f;
    for (const auto &key : a_keys)
    {
        if (!std::isfinite(key.timeSeconds) || key.timeSeconds < 0.0f || key.timeSeconds <= previous ||
            key.timeSeconds > a_duration || !math::is_finite(key.value))
        {
            return false;
        }
        if constexpr (std::is_same_v<T, math::floatQuaternion>)
        {
            if (!is_unit_rotation(key.value))
            {
                return false;
            }
        }
        previous = key.timeSeconds;
    }
    return true;
}

/// @brief Render が参照する Joint Index と Ozz に渡す Clip の不変条件を公開前に検証する
bool is_valid_skin(const SkinnedMeshData &a_skin, std::size_t a_vertexCount) noexcept
{
    const auto jointCount = a_skin.joints.size();
    if (jointCount == 0 || jointCount > detail::k_maxSkinJoints || a_skin.clips.empty() ||
        a_skin.clips.size() > detail::k_maxSkinClips || a_skin.vertices.size() != a_vertexCount)
    {
        return false;
    }
    for (std::size_t index = 0; index < jointCount; ++index)
    {
        const auto &joint = a_skin.joints[index];
        if (joint.parent < -1 || joint.parent >= static_cast<std::int32_t>(index) || !is_skin_name(joint.name) ||
            !math::is_finite(joint.restPose.position) || !math::is_finite(joint.restPose.scale) ||
            !is_unit_rotation(joint.restPose.rotation) || !math::is_finite(joint.inverseBind))
        {
            return false;
        }
    }
    for (const auto &clip : a_skin.clips)
    {
        if (!is_skin_name(clip.name) || !std::isfinite(clip.durationSeconds) || clip.durationSeconds <= 0.0f ||
            clip.tracks.size() != jointCount)
        {
            return false;
        }
        for (const auto &track : clip.tracks)
        {
            if (!track.translationCurve.is_valid(track.translations.size()) ||
                !track.rotationCurve.is_valid(track.rotations.size()) || !track.scaleCurve.is_valid(track.scales.size()) ||
                !valid_animation_keys(track.translations, clip.durationSeconds) ||
                !valid_animation_keys(track.rotations, clip.durationSeconds) ||
                !valid_animation_keys(track.scales, clip.durationSeconds))
            {
                return false;
            }
        }
    }
    for (const auto &vertex : a_skin.vertices)
    {
        float weightSum = 0.0f;
        for (std::size_t influence = 0; influence < vertex.joints.size(); ++influence)
        {
            const auto weight = vertex.weights[influence];
            if (vertex.joints[influence] >= jointCount || !std::isfinite(weight) || weight < 0.0f || weight > 1.0f)
            {
                return false;
            }
            weightSum += weight;
        }
        if (std::abs(weightSum - 1.0f) > 1e-4f)
        {
            return false;
        }
    }
    return true;
}
} // namespace

MeshData::MeshData(MeshDescriptor a_descriptor) noexcept : m_descriptor(std::move(a_descriptor))
{
}

Result<MeshData> MeshData::create(MeshDescriptor a_descriptor)
{
    // 同じ Index で全属性を参照するため、任意属性も頂点数を一致させる
    const auto count = a_descriptor.positions.size();
    if (a_descriptor.indices.valueless_by_exception() || count == 0 ||
        count > (std::numeric_limits<std::uint32_t>::max)() ||
        (!a_descriptor.normals.empty() && a_descriptor.normals.size() != count) ||
        (!a_descriptor.uv0.empty() && a_descriptor.uv0.size() != count))
    {
        return Result<MeshData>::failure({ErrorCategory::InvalidArgument, "MeshData.create.attributes"});
    }
    for (const auto &position : a_descriptor.positions)
    {
        if (!math::is_finite(position))
            return Result<MeshData>::failure({ErrorCategory::InvalidArgument, "MeshData.create.position"});
    }
    for (const auto &uv : a_descriptor.uv0)
    {
        if (!math::is_finite(uv))
            return Result<MeshData>::failure({ErrorCategory::InvalidArgument, "MeshData.create.uv"});
    }
    for (auto &normal : a_descriptor.normals)
    {
        auto normalized = math::normalize(normal);
        if (!normalized.has_value())
            return Result<MeshData>::failure({ErrorCategory::InvalidArgument, "MeshData.create.normal"});
        normal = normalized.take_value();
    }
    const bool areIndicesValid = std::visit(
        [count](const auto &a_indices)
        {
            if (a_indices.empty() || a_indices.size() % 3 != 0 ||
                a_indices.size() > (std::numeric_limits<std::uint32_t>::max)())
                return false;
            for (const auto index : a_indices)
                if (index >= count)
                    return false;
            return true;
        },
        a_descriptor.indices);
    if (!areIndicesValid)
        return Result<MeshData>::failure({ErrorCategory::InvalidArgument, "MeshData.create.indices"});
    if (a_descriptor.skin && !is_valid_skin(*a_descriptor.skin, count))
    {
        return Result<MeshData>::failure({ErrorCategory::InvalidArgument, "MeshData.create.skin"});
    }
    return Result<MeshData>::success(MeshData(std::move(a_descriptor)));
}

Result<MeshData> MeshData::remap_vertices(std::span<const std::uint32_t> a_sourceVertices,
    std::vector<std::uint32_t> a_indices, std::stop_token a_stop) const
{
    using R = Result<MeshData>;
    const auto count = a_sourceVertices.size();
    constexpr auto k_maxElements = (std::numeric_limits<std::uint32_t>::max)();
    if (count == 0 || count > k_maxElements || a_indices.empty() || a_indices.size() > k_maxElements ||
        a_indices.size() % 3 != 0 || std::ranges::any_of(a_indices, [count](auto a_index) { return a_index >= count; }))
    {
        return R::failure({ErrorCategory::InvalidArgument, "MeshData.remap_vertices.indices"});
    }
    try
    {
        MeshDescriptor packed;
        const auto sourcePositions = positions();
        const auto sourceNormals = normals();
        const auto sourceUv = uv0();
        packed.positions.reserve(count);
        if (!sourceNormals.empty())
        {
            packed.normals.reserve(count);
        }
        if (!sourceUv.empty())
        {
            packed.uv0.reserve(count);
        }
        std::shared_ptr<SkinnedMeshData> packedSkin;
        if (m_descriptor.skin)
        {
            // Vertex の再採番では Geometry と同じ順に Weight を移し、Clip の番号を維持する
            packedSkin = std::make_shared<SkinnedMeshData>();
            packedSkin->joints = m_descriptor.skin->joints;
            packedSkin->clips = m_descriptor.skin->clips;
            packedSkin->vertices.reserve(count);
        }
        for (const auto source : a_sourceVertices)
        {
            if (a_stop.stop_requested())
            {
                return R::failure({ErrorCategory::InvalidState, "MeshData.remap_vertices.cancelled"});
            }
            if (source >= sourcePositions.size())
            {
                return R::failure({ErrorCategory::InvalidArgument, "MeshData.remap_vertices.source"});
            }
            packed.positions.push_back(sourcePositions[source]);
            if (!sourceNormals.empty())
            {
                packed.normals.push_back(sourceNormals[source]);
            }
            if (!sourceUv.empty())
            {
                packed.uv0.push_back(sourceUv[source]);
            }
            if (packedSkin)
            {
                packedSkin->vertices.push_back(m_descriptor.skin->vertices[source]);
            }
        }
        packed.skin = std::move(packedSkin);
        if (index_format() == MeshIndexFormat::Uint16 && count - 1 <= (std::numeric_limits<std::uint16_t>::max)())
        {
            packed.indices = std::vector<std::uint16_t>(a_indices.begin(), a_indices.end());
        }
        else
        {
            packed.indices = std::move(a_indices);
        }
        return R::success(MeshData(std::move(packed)));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "MeshData.remap_vertices.allocation"});
    }
}

std::span<const math::float3> MeshData::positions() const noexcept
{
    return m_descriptor.positions;
}
std::span<const math::float3> MeshData::normals() const noexcept
{
    return m_descriptor.normals;
}
std::span<const math::float2> MeshData::uv0() const noexcept
{
    return m_descriptor.uv0;
}
Result<void> MeshData::replace_animation_clips(std::vector<AnimationClipDesc> a_clips)
{
    if (!m_descriptor.skin)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshData.skin_missing"});
    }
    try
    {
        auto skin = std::make_shared<SkinnedMeshData>();
        skin->vertices = m_descriptor.skin->vertices;
        skin->joints = m_descriptor.skin->joints;
        skin->clips = std::move(a_clips);
        if (!is_valid_skin(*skin, m_descriptor.positions.size()))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshData.animation_clips"});
        }
        m_descriptor.skin = std::move(skin);
        return Result<void>::success();
    }
    catch (const std::bad_alloc &)
    {
        return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshData.animation_allocation"});
    }
}

const std::shared_ptr<const SkinnedMeshData> &MeshData::skin() const noexcept
{
    return m_descriptor.skin;
}
MeshIndexFormat MeshData::index_format() const noexcept
{
    return std::holds_alternative<std::vector<std::uint16_t>>(m_descriptor.indices) ? MeshIndexFormat::Uint16
                                                                                    : MeshIndexFormat::Uint32;
}
std::uint32_t MeshData::index_count() const noexcept
{
    return std::visit([](const auto &a_indices) { return static_cast<std::uint32_t>(a_indices.size()); },
                      m_descriptor.indices);
}
std::span<const std::uint16_t> MeshData::indices16() const noexcept
{
    const auto *indices = std::get_if<std::vector<std::uint16_t>>(&m_descriptor.indices);
    return indices ? std::span<const std::uint16_t>(*indices) : std::span<const std::uint16_t>{};
}
std::span<const std::uint32_t> MeshData::indices32() const noexcept
{
    const auto *indices = std::get_if<std::vector<std::uint32_t>>(&m_descriptor.indices);
    return indices ? std::span<const std::uint32_t>(*indices) : std::span<const std::uint32_t>{};
}
} // namespace cue

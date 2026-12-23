#include "GlbSkin.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <string_view>
#include <utility>

#include <assimp/scene.h>

#include "GlbSource.h"

namespace cue::detail
{
namespace
{
constexpr auto k_missingJoint = std::numeric_limits<std::uint16_t>::max();

/// @brief Assimp の列 Vector 用行列を CueEngine の行 Vector 用に読み替える
math::float4x4 to_cue_matrix(const aiMatrix4x4 &a_source) noexcept
{
    math::float4x4 result;
    result.values = {{{a_source.a1, a_source.b1, a_source.c1, a_source.d1},
                      {a_source.a2, a_source.b2, a_source.c2, a_source.d2},
                      {a_source.a3, a_source.b3, a_source.c3, a_source.d3},
                      {a_source.a4, a_source.b4, a_source.c4, a_source.d4}}};
    return result;
}

using JointNames = std::map<std::string_view, std::size_t, std::less<>>;

/// @brief Assimp Scene の Node を GLB の元番号と対にして、親を先に登録する
Result<void> read_joints(const aiNode &a_root, const GlbSkinSource &a_source, GlbSkin &a_skin,
                         JointNames &a_names, std::vector<std::uint16_t> &a_nodes)
{
    struct SourceNode final
    {
        const aiNode *node;
        std::uint32_t id;
        std::int32_t parent;
    };
    std::vector<SourceNode> pending;
    if (a_source.roots.size() == 1)
    {
        pending.push_back({&a_root, a_source.roots.front(), -1});
    }
    else
    {
        // Assimp が複数 Root をまとめるために挿入した Node は、元の骨格に含めない
        if (a_root.mNumChildren != a_source.roots.size() || a_root.mNumMeshes != 0)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.scene_roots"});
        }
        for (auto index = a_root.mNumChildren; index > 0; --index)
        {
            pending.push_back({a_root.mChildren[index - 1], a_source.roots[index - 1], -1});
        }
    }
    auto &joints = a_skin.mesh->joints;
    auto &nodes = a_nodes;
    nodes.assign(a_source.nodes.size(), k_missingJoint);
    bool hasMesh = false;
    while (!pending.empty())
    {
        const auto [node, sourceId, parent] = pending.back();
        pending.pop_back();
        if (!node || sourceId >= nodes.size() || nodes[sourceId] != k_missingJoint || joints.size() >= k_missingJoint ||
            node->mNumChildren != a_source.nodes[sourceId].children.size() || (node->mNumMeshes != 0 && hasMesh))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.node_layout"});
        }
        hasMesh |= node->mNumMeshes != 0;
        const std::string_view name(node->mName.C_Str(), node->mName.length);
        if (!a_names.emplace(name, joints.size()).second)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.ambiguous_node_name"});
        }
        const auto &source = a_source.nodes[sourceId];
        auto pose = source.restPose ? Result<math::floatTransform>::success(*source.restPose)
                                    : math::decompose_transform(to_cue_matrix(node->mTransformation));
        if (!pose.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.rest_pose:" + std::string(name)});
        }
        nodes[sourceId] = static_cast<std::uint16_t>(joints.size());
        joints.push_back({std::string(name), parent, pose.take_value(), {}});
        for (auto index = node->mNumChildren; index > 0; --index)
        {
            pending.push_back({node->mChildren[index - 1], source.children[index - 1], nodes[sourceId]});
        }
    }

    // 匿名 Node と aiBone は Assimp が別名を生成するため、同一性は元の Skin Joint 番号で確定する
    a_skin.jointIndices.reserve(a_source.joints.size());
    for (const auto nodeId : a_source.joints)
    {
        if (nodeId >= nodes.size() || nodes[nodeId] == k_missingJoint ||
            std::ranges::find(a_skin.jointIndices, nodes[nodeId]) != a_skin.jointIndices.end())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.joint_node"});
        }
        a_skin.jointIndices.push_back(nodes[nodeId]);
    }
    return Result<void>::success();
}

/// @brief Assimp の Tick を秒に戻し、GLB の XYZ Vector を保存する
std::vector<AnimationKey<math::float3>> read_vector_keys(std::span<const aiVectorKey> a_keys, double a_rate)
{
    std::vector<AnimationKey<math::float3>> keys;
    keys.reserve(a_keys.size());
    for (const auto &key : a_keys)
    {
        keys.push_back({static_cast<float>(key.mTime / a_rate), {key.mValue.x, key.mValue.y, key.mValue.z}});
    }
    return keys;
}

/// @brief 回転を単位 Quaternion に揃える。各 Key の有限値と時刻は MeshData でも検証される
Result<AnimationTrackDesc> read_track(const aiNodeAnim &a_track, double a_rate)
{
    AnimationTrackDesc track;
    track.translations = read_vector_keys({a_track.mPositionKeys, a_track.mNumPositionKeys}, a_rate);
    track.scales = read_vector_keys({a_track.mScalingKeys, a_track.mNumScalingKeys}, a_rate);
    track.rotations.reserve(a_track.mNumRotationKeys);
    for (const auto &key : std::span(a_track.mRotationKeys, a_track.mNumRotationKeys))
    {
        auto rotation = math::normalize(math::floatQuaternion{key.mValue.x, key.mValue.y, key.mValue.z, key.mValue.w});
        if (!rotation.has_value())
        {
            return Result<AnimationTrackDesc>::failure({ErrorCategory::InvalidArgument, "GlbSkin.rotation_key"});
        }
        track.rotations.push_back({static_cast<float>(key.mTime / a_rate), rotation.take_value()});
    }
    return Result<AnimationTrackDesc>::success(std::move(track));
}

/// @brief Ozz 用に全 Joint の Track を親子順で並べ、未指定の成分は空のまま残す
Result<void> read_clips(const aiScene &a_scene, const JointNames &a_names, SkinnedMeshData &a_skin,
                        const GlbSkinSource &a_source, std::span<const std::uint16_t> a_nodes)
{
    if (a_scene.mNumAnimations != a_source.curves.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.animation_count"});
    }
    for (const auto *animation : std::span(a_scene.mAnimations, a_scene.mNumAnimations))
    {
        if (!animation || !std::isfinite(animation->mTicksPerSecond) || animation->mTicksPerSecond <= 0.0 ||
            animation->mNumMeshChannels != 0 || animation->mNumMorphMeshChannels != 0 || animation->mNumChannels == 0)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.animation"});
        }
        AnimationClipDesc clip;
        clip.name = animation->mName.length != 0 ? animation->mName.C_Str()
                                                 : "Animation " + std::to_string(a_skin.clips.size() + 1);
        clip.durationSeconds = static_cast<float>(animation->mDuration / animation->mTicksPerSecond);
        clip.tracks.resize(a_skin.joints.size());
        std::vector<bool> visited(a_skin.joints.size(), false);
        for (const auto *channel : std::span(animation->mChannels, animation->mNumChannels))
        {
            if (!channel)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.animation_channel"});
            }
            const auto joint = a_names.find(std::string_view(channel->mNodeName.C_Str(), channel->mNodeName.length));
            if (joint == a_names.end() || visited[joint->second])
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.animation_target"});
            }
            auto track = read_track(*channel, animation->mTicksPerSecond);
            if (!track.has_value())
            {
                return Result<void>::failure(*track.try_error());
            }
            visited[joint->second] = true;
            clip.tracks[joint->second] = track.take_value();
        }
        // 元 Node 番号を通して該当成分だけ復元し、別成分の LINEAR や基準姿勢は変更しない
        for (const auto &[node, curves] : a_source.curves[a_skin.clips.size()])
        {
            if (node >= a_nodes.size() || a_nodes[node] == k_missingJoint || !visited[a_nodes[node]])
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.curve_target"});
            }
            auto &track = clip.tracks[a_nodes[node]];
            const auto replace = [&](const auto &a_keys, const auto &a_curve, auto &a_target, auto &a_targetCurve)
            {
                if (!a_keys.empty())
                {
                    a_target = a_keys;
                    a_targetCurve = a_curve;
                    clip.durationSeconds = (std::max)(clip.durationSeconds, a_keys.back().timeSeconds);
                }
            };
            replace(curves.translations, curves.translationCurve, track.translations, track.translationCurve);
            replace(curves.rotations, curves.rotationCurve, track.rotations, track.rotationCurve);
            replace(curves.scales, curves.scaleCurve, track.scales, track.scaleCurve);
        }
        a_skin.clips.push_back(std::move(clip));
    }
    return Result<void>::success();
}
} // namespace

Result<GlbSkin> read_glb_skin(const aiScene &a_scene, const GlbSkinSource &a_source)
{
    GlbSkin skin{std::make_shared<SkinnedMeshData>(), {}};
    JointNames names;
    std::vector<std::uint16_t> nodes;
    const auto joints = read_joints(*a_scene.mRootNode, a_source, skin, names, nodes);
    if (!joints.has_value())
    {
        return Result<GlbSkin>::failure(*joints.try_error());
    }
    const auto &first = *a_scene.mMeshes[0];
    if (first.mNumBones != skin.jointIndices.size())
    {
        return Result<GlbSkin>::failure({ErrorCategory::InvalidArgument, "GlbSkin.bone_count"});
    }
    for (std::size_t index = 0; index < skin.jointIndices.size(); ++index)
    {
        skin.mesh->joints[skin.jointIndices[index]].inverseBind = to_cue_matrix(first.mBones[index]->mOffsetMatrix);
    }
    const auto clips = read_clips(a_scene, names, *skin.mesh, a_source, nodes);
    return clips.has_value() ? Result<GlbSkin>::success(std::move(skin)) : Result<GlbSkin>::failure(*clips.try_error());
}

Result<void> append_glb_skin_vertices(const aiMesh &a_mesh, GlbSkin &a_skin)
{
    if (a_mesh.mNumBones != a_skin.jointIndices.size())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.bone_count"});
    }
    auto &vertices = a_skin.mesh->vertices;
    const auto first = vertices.size();
    vertices.resize(first + a_mesh.mNumVertices);
    for (std::size_t index = 0; index < a_skin.jointIndices.size(); ++index)
    {
        const auto joint = a_skin.jointIndices[index];
        const auto &bone = *a_mesh.mBones[index];
        if (to_cue_matrix(bone.mOffsetMatrix) != a_skin.mesh->joints[joint].inverseBind)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.inverse_bind_disagreement"});
        }
        for (const auto &[vertexId, weight] : std::span(bone.mWeights, bone.mNumWeights))
        {
            if (vertexId >= a_mesh.mNumVertices || !std::isfinite(weight) || weight < 0.0f || weight > 1.0f)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.weight"});
            }
            if (weight == 0.0f)
            {
                continue;
            }
            auto &vertex = vertices[first + vertexId];
            std::size_t influence = 0;
            while (influence < vertex.joints.size() && vertex.weights[influence] != 0.0f &&
                   vertex.joints[influence] != joint)
            {
                ++influence;
            }
            if (influence == vertex.joints.size())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.influence_limit"});
            }
            vertex.joints[influence] = joint;
            vertex.weights[influence] += weight;
        }
    }
    for (auto &vertex : std::span(vertices).subspan(first))
    {
        const auto sum = std::accumulate(vertex.weights.begin(), vertex.weights.end(), 0.0f);
        if (!std::isfinite(sum) || sum <= 0.0f)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbSkin.unweighted_vertex"});
        }
        for (auto &weight : vertex.weights)
        {
            weight /= sum;
        }
    }
    return Result<void>::success();
}
} // namespace cue::detail

#include <Animation/SkeletalAnimation.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <new>
#include <utility>
#include <vector>

#include <ozz/animation/offline/animation_builder.h>
#include <ozz/animation/offline/raw_animation.h>
#include <ozz/animation/offline/raw_skeleton.h>
#include <ozz/animation/offline/skeleton_builder.h>
#include <ozz/animation/runtime/animation.h>
#include <ozz/animation/runtime/blending_job.h>
#include <ozz/animation/runtime/local_to_model_job.h>
#include <ozz/animation/runtime/sampling_job.h>
#include <ozz/animation/runtime/skeleton.h>
#include <ozz/base/maths/simd_math.h>
#include <ozz/base/maths/soa_transform.h>
#include <ozz/base/memory/unique_ptr.h>

namespace cue
{
namespace
{
using ozzRawJoint = ozz::animation::offline::RawSkeleton::Joint;
using ozzRawAnimation = ozz::animation::offline::RawAnimation;

/// @brief 座標系を変えず、Clip と基準姿勢に共通する 3 成分を渡す
[[nodiscard]] ozz::math::Float3 ozz_vector(math::float3 a_value) noexcept
{
    return {a_value.x, a_value.y, a_value.z};
}

/// @brief Cue と ozz が共有する x / y / z / w の順に回転を渡す
[[nodiscard]] ozz::math::Quaternion ozz_rotation(math::floatQuaternion a_value) noexcept
{
    return {a_value.x, a_value.y, a_value.z, a_value.w};
}

/// @brief ozz の Clip が半精度へ圧縮したときに非有限値が生じない位置・拡縮だけを通す
[[nodiscard]] bool fits_compressed_vector(math::float3 a_value) noexcept
{
    constexpr float k_halfMax = 65504.0f;
    return std::abs(a_value.x) <= k_halfMax && std::abs(a_value.y) <= k_halfMax && std::abs(a_value.z) <= k_halfMax;
}

/// @brief 未指定 Channel は単位値を仮定せず、作者が保存した基準姿勢を保持する
template <typename Output>
[[nodiscard]] bool convert_vector_keys(const std::vector<AnimationKey<math::float3>> &a_keys,
                                       math::float3 a_rest, Output &a_output)
{
    if (a_keys.empty())
    {
        if (!fits_compressed_vector(a_rest))
        {
            return false;
        }
        a_output.push_back({0.0f, ozz_vector(a_rest)});
        return true;
    }
    a_output.reserve(a_keys.size());
    for (const auto &key : a_keys)
    {
        if (!std::isfinite(key.timeSeconds) || !fits_compressed_vector(key.value))
        {
            return false;
        }
        a_output.push_back({key.timeSeconds, ozz_vector(key.value)});
    }
    return true;
}

/// @brief 有効な単位回転だけを Clip Compiler へ渡す
[[nodiscard]] bool convert_rotation_keys(const std::vector<AnimationKey<math::floatQuaternion>> &a_keys,
                                         const ozz::math::Quaternion &a_rest,
                                         ozzRawAnimation::JointTrack::Rotations &a_output)
{
    if (a_keys.empty())
    {
        a_output.push_back({0.0f, a_rest});
        return true;
    }
    a_output.reserve(a_keys.size());
    for (const auto &key : a_keys)
    {
        auto rotation = math::normalize(key.value);
        if (!std::isfinite(key.timeSeconds) || !rotation.has_value())
        {
            return false;
        }
        a_output.push_back({key.timeSeconds, ozz_rotation(*rotation.try_value())});
    }
    return true;
}

/// @brief SkeletonBuilder と同じ深さ優先順を記録し、Clip と出力を元番号へ対応付ける
[[nodiscard]] bool convert_joint(std::size_t a_index, std::span<const SkeletalJointDesc> a_joints,
                                  const std::vector<std::vector<std::size_t>> &a_children,
                                  ozzRawJoint &a_output, std::vector<std::size_t> &a_sourceIndices)
{
    const auto &joint = a_joints[a_index];
    const auto &rest = joint.restPose;
    auto rotation = math::normalize(rest.rotation);
    if (!math::is_finite(rest.position) || !math::is_finite(rest.scale) || !rotation.has_value() ||
        joint.name.find('\0') != std::string::npos)
    {
        return false;
    }
    a_output.name.assign(joint.name.data(), joint.name.size());
    a_output.transform = {ozz_vector(rest.position), ozz_rotation(*rotation.try_value()), ozz_vector(rest.scale)};
    a_sourceIndices.push_back(a_index);

    const auto &children = a_children[a_index];
    a_output.children.resize(children.size());
    for (std::size_t index = 0; index < children.size(); ++index)
    {
        if (!convert_joint(children[index], a_joints, a_children, a_output.children[index], a_sourceIndices))
        {
            return false;
        }
    }
    return true;
}

/// @brief 基準姿勢を補って元の Track を runtime Skeleton の順に並べ直す
[[nodiscard]] ozz::unique_ptr<ozz::animation::Animation> convert_clip(
    const AnimationClipDesc &a_clip, std::span<const SkeletalJointDesc> a_joints,
    std::span<const std::size_t> a_sourceIndices)
{
    if (!std::isfinite(a_clip.durationSeconds) || a_clip.durationSeconds <= 0.0f ||
        a_clip.tracks.size() != a_joints.size() || a_clip.name.find('\0') != std::string::npos)
    {
        return {};
    }
    ozzRawAnimation raw;
    raw.duration = a_clip.durationSeconds;
    raw.name.assign(a_clip.name.data(), a_clip.name.size());
    raw.tracks.resize(a_sourceIndices.size());
    for (std::size_t index = 0; index < a_sourceIndices.size(); ++index)
    {
        const auto sourceIndex = a_sourceIndices[index];
        const auto &source = a_clip.tracks[sourceIndex];
        const auto &rest = a_joints[sourceIndex].restPose;
        const auto rotation = math::normalize(rest.rotation);
        auto &target = raw.tracks[index];
        if (!rotation.has_value() || !convert_vector_keys(source.translations, rest.position, target.translations) ||
            !convert_rotation_keys(source.rotations, ozz_rotation(*rotation.try_value()), target.rotations) ||
            !convert_vector_keys(source.scales, rest.scale, target.scales))
        {
            return {};
        }
    }
    return ozz::animation::offline::AnimationBuilder{}(raw);
}
} // namespace

struct SkeletalAnimation::State final
{
    ozz::unique_ptr<ozz::animation::Skeleton> skeleton;
    std::vector<ozz::unique_ptr<ozz::animation::Animation>> clips;
    std::vector<std::size_t> sourceIndices;
    ozz::animation::SamplingJob::Context sampling;
    ozz::animation::SamplingJob::Context transitionSampling;
    std::vector<ozz::math::SoaTransform> localPose;
    std::vector<ozz::math::SoaTransform> fromPose;
    std::vector<ozz::math::SoaTransform> blendedPose;
    std::vector<ozz::math::Float4x4> modelPose;
    std::vector<math::float4x4> convertedPose;
};

SkeletalAnimation::SkeletalAnimation(ConstructionKey, std::unique_ptr<State> a_state) noexcept
    : m_state(std::move(a_state))
{
}

SkeletalAnimation::~SkeletalAnimation() = default;

Result<std::unique_ptr<SkeletalAnimation>> SkeletalAnimation::create(std::span<const SkeletalJointDesc> a_joints,
                                                                    std::span<const AnimationClipDesc> a_clips)
{
    using animationResult = Result<std::unique_ptr<SkeletalAnimation>>;
    if (a_joints.empty() || a_joints.size() > ozz::animation::Skeleton::kMaxJoints)
    {
        return animationResult::failure({ErrorCategory::InvalidArgument, "Animation.skeleton_size"});
    }
    if (a_clips.empty())
    {
        return animationResult::failure({ErrorCategory::InvalidArgument, "Animation.no_clips"});
    }
    try
    {
        std::vector<std::size_t> roots;
        std::vector<std::vector<std::size_t>> children(a_joints.size());
        for (std::size_t index = 0; index < a_joints.size(); ++index)
        {
            const auto parent = a_joints[index].parent;
            if (parent == -1)
            {
                roots.push_back(index);
            }
            else if (parent >= 0 && static_cast<std::size_t>(parent) < index)
            {
                children[static_cast<std::size_t>(parent)].push_back(index);
            }
            else
            {
                return animationResult::failure({ErrorCategory::InvalidArgument, "Animation.parent_order"});
            }
        }

        auto state = std::make_unique<State>();
        state->sourceIndices.reserve(a_joints.size());
        ozz::animation::offline::RawSkeleton rawSkeleton;
        rawSkeleton.roots.resize(roots.size());
        for (std::size_t index = 0; index < roots.size(); ++index)
        {
            if (!convert_joint(roots[index], a_joints, children, rawSkeleton.roots[index], state->sourceIndices))
            {
                return animationResult::failure({ErrorCategory::InvalidArgument, "Animation.joint_rest_pose"});
            }
        }

        state->skeleton = ozz::animation::offline::SkeletonBuilder{}(rawSkeleton);
        if (!state->skeleton)
        {
            return animationResult::failure({ErrorCategory::InvalidArgument, "Animation.build_skeleton"});
        }
        state->clips.reserve(a_clips.size());
        for (const auto &clip : a_clips)
        {
            auto compiled = convert_clip(clip, a_joints, state->sourceIndices);
            if (!compiled)
            {
                return animationResult::failure({ErrorCategory::InvalidArgument, "Animation.build_clip"});
            }
            state->clips.push_back(std::move(compiled));
        }

        state->sampling.Resize(state->skeleton->num_joints());
        state->transitionSampling.Resize(state->skeleton->num_joints());
        state->localPose.resize(static_cast<std::size_t>(state->skeleton->num_soa_joints()));
        state->fromPose.resize(state->localPose.size());
        state->blendedPose.resize(state->localPose.size());
        state->modelPose.resize(a_joints.size());
        state->convertedPose.resize(a_joints.size());
        return animationResult::success(std::make_unique<SkeletalAnimation>(ConstructionKey{}, std::move(state)));
    }
    catch (const std::bad_alloc &)
    {
        return animationResult::failure({ErrorCategory::PlatformFailure, "Animation.allocate"});
    }
}

Result<void> SkeletalAnimation::sample(std::size_t a_clipIndex, float a_timeSeconds,
                                       std::span<math::float4x4> a_modelMatrices,
                                       std::optional<AnimationTransitionSample> a_transition)
{
    auto &state = *m_state;
    if (a_clipIndex >= state.clips.size() || !std::isfinite(a_timeSeconds) ||
        a_modelMatrices.size() != state.sourceIndices.size() || (a_transition &&
            (a_transition->fromClip >= state.clips.size() || !std::isfinite(a_transition->fromTimeSeconds) ||
             !(a_transition->weight >= 0.0f && a_transition->weight <= 1.0f))))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.sample_arguments"});
    }

    const auto runSampling = [&state](std::size_t a_index, float a_time,
                                     ozz::animation::SamplingJob::Context &a_context,
                                     std::vector<ozz::math::SoaTransform> &a_pose)
    {
        const auto *clip = state.clips[a_index].get();
        ozz::animation::SamplingJob sampling;
        sampling.animation = clip;
        sampling.context = &a_context;
        sampling.ratio = std::clamp(a_time, 0.0f, clip->duration()) / clip->duration();
        sampling.output = {a_pose.data(), a_pose.size()};
        return sampling.Run();
    };
    if (!runSampling(a_clipIndex, a_timeSeconds, state.sampling, state.localPose))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Animation.sample_pose"});
    }

    const auto *localPose = &state.localPose;
    if (a_transition && a_transition->weight < 1.0f)
    {
        if (!runSampling(a_transition->fromClip, a_transition->fromTimeSeconds,
                         state.transitionSampling, state.fromPose))
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Animation.sample_transition"});
        }
        // Model 行列の補間ではなく Joint の Local TRS を先に混ぜ、骨格の親子関係を保つ
        std::array<ozz::animation::BlendingJob::Layer, 2> layers;
        layers[0].weight = 1.0f - a_transition->weight;
        layers[0].transform = {state.fromPose.data(), state.fromPose.size()};
        layers[1].weight = a_transition->weight;
        layers[1].transform = {state.localPose.data(), state.localPose.size()};
        ozz::animation::BlendingJob blend;
        blend.layers = {layers.data(), layers.size()};
        blend.rest_pose = state.skeleton->joint_rest_poses();
        blend.output = {state.blendedPose.data(), state.blendedPose.size()};
        if (!blend.Run())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Animation.blend_pose"});
        }
        localPose = &state.blendedPose;
    }

    ozz::animation::LocalToModelJob hierarchy;
    hierarchy.skeleton = state.skeleton.get();
    hierarchy.input = {localPose->data(), localPose->size()};
    hierarchy.output = {state.modelPose.data(), state.modelPose.size()};
    if (!hierarchy.Run())
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Animation.evaluate_hierarchy"});
    }

    for (std::size_t index = 0; index < state.sourceIndices.size(); ++index)
    {
        auto &matrix = state.convertedPose[state.sourceIndices[index]];
        // ozz の列 Vector 行列を転置し、Translation を Cue の第 4 行へ置く
        for (std::size_t row = 0; row < matrix.values.size(); ++row)
        {
            ozz::math::StorePtrU(state.modelPose[index].cols[row], matrix.values[row].data());
        }
        if (!math::is_finite(matrix))
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Animation.non_finite_pose"});
        }
    }
    std::ranges::copy(state.convertedPose, a_modelMatrices.begin());
    return Result<void>::success();
}
} // namespace cue

#include <Animation/SkeletalAnimation.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <new>
#include <type_traits>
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

/// @brief STEP は Key の時刻で切り替え、CUBICSPLINE は秒単位の接線を区間幅で補正する
template <typename T>
[[nodiscard]] bool sample_curve(const std::vector<AnimationKey<T>> &a_keys, const AnimationCurve<T> &a_curve,
                                float a_time, T &a_value)
{
    const auto next = std::ranges::upper_bound(a_keys, a_time, {}, &AnimationKey<T>::timeSeconds);
    if (next == a_keys.begin() || next == a_keys.end() || a_curve.interpolation == AnimationInterpolation::Step)
    {
        a_value = (next == a_keys.begin() ? *next : *(next - 1)).value;
    }
    else if (a_curve.interpolation == AnimationInterpolation::Linear)
    {
        const auto &start = *(next - 1);
        const auto t = (a_time - start.timeSeconds) / (next->timeSeconds - start.timeSeconds);
        if constexpr (std::is_same_v<T, math::floatQuaternion>)
        {
            auto value = math::slerp(start.value, next->value, t);
            if (!value.has_value())
            {
                return false;
            }
            a_value = value.take_value();
        }
        else
        {
            a_value = math::lerp(start.value, next->value, t);
        }
    }
    else
    {
        const auto left = static_cast<std::size_t>(next - a_keys.begin()) - 1;
        const auto &start = a_keys[left];
        const auto &end = *next;
        const auto duration = end.timeSeconds - start.timeSeconds;
        const auto t = (a_time - start.timeSeconds) / duration;
        const auto interpolate = [&](float T::*a_member)
        {
            const auto out = a_curve.tangents[left].outgoing.*a_member;
            const auto in = a_curve.tangents[left + 1].incoming.*a_member;
            return (1.0f + t * t * (2.0f * t - 3.0f)) * (start.value.*a_member) +
                   t * t * (3.0f - 2.0f * t) * (end.value.*a_member) +
                   t * (1.0f - t) * duration * ((1.0f - t) * out - t * in);
        };
        a_value.x = interpolate(&T::x);
        a_value.y = interpolate(&T::y);
        a_value.z = interpolate(&T::z);
        if constexpr (std::is_same_v<T, math::floatQuaternion>)
        {
            a_value.w = interpolate(&T::w);
        }
    }
    if constexpr (std::is_same_v<T, math::floatQuaternion>)
    {
        auto unit = math::normalize(a_value);
        if (!unit.has_value())
        {
            return false;
        }
        a_value = unit.take_value();
    }
    return math::is_finite(a_value);
}

/// @brief ozz の通常サンプル後、該当 Joint と成分だけを置き換えてからブレンドする
struct CurveTrack final
{
    std::size_t joint;
    AnimationTrackDesc track;

    /// @brief 骨格の深さ優先順の一つの SIMD Lane だけを更新する
    [[nodiscard]] bool apply(float a_time, ozz::math::SoaTransform &a_pose) const
    {
        const auto lane = static_cast<int>(joint % 4);
        const auto write = [lane](ozz::math::SimdFloat4 &a_target, float a_value)
        {
            a_target = ozz::math::SetI(a_target, ozz::math::simd_float4::Load1(a_value), lane);
        };
        const auto sample = [&]<typename T>(const std::vector<AnimationKey<T>> &a_keys,
                                            const AnimationCurve<T> &a_curve, auto &a_output)
        {
            if (a_curve.interpolation == AnimationInterpolation::Linear)
            {
                return true;
            }
            T value{};
            if (!sample_curve(a_keys, a_curve, a_time, value))
            {
                return false;
            }
            write(a_output.x, value.x);
            write(a_output.y, value.y);
            write(a_output.z, value.z);
            if constexpr (std::is_same_v<T, math::floatQuaternion>)
            {
                write(a_output.w, value.w);
            }
            return true;
        };
        return sample(track.translations, track.translationCurve, a_pose.translation) &&
               sample(track.rotations, track.rotationCurve, a_pose.rotation) &&
               sample(track.scales, track.scaleCurve, a_pose.scale);
    }
};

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
        if (!source.translationCurve.is_valid(source.translations.size()) ||
            !source.rotationCurve.is_valid(source.rotations.size()) || !source.scaleCurve.is_valid(source.scales.size()) ||
            !rotation.has_value() || !convert_vector_keys(source.translations, rest.position, target.translations) ||
            !convert_rotation_keys(source.rotations, ozz_rotation(*rotation.try_value()), target.rotations) ||
            !convert_vector_keys(source.scales, rest.scale, target.scales))
        {
            return {};
        }
    }
    return ozz::animation::offline::AnimationBuilder{}(raw);
}
/// @brief 非ゼロの方向差を回転へ変換する。逆向きのときは直交する回転軸を選ぶ
[[nodiscard]] math::float4x4 align_direction(math::float3 a_from, math::float3 a_to)
{
    const auto from = math::normalize(a_from);
    const auto to = math::normalize(a_to);
    if (!from.has_value() || !to.has_value())
    {
        return math::float4x4::identity();
    }
    const auto &source = *from.try_value();
    const auto &target = *to.try_value();
    auto axis = math::cross(source, target);
    const auto cosine = std::clamp(math::dot(source, target), -1.0f, 1.0f);
    if (math::length(axis) < 1.0e-6f)
    {
        if (cosine > 0.0f)
        {
            return math::float4x4::identity();
        }
        axis = math::cross(source, std::abs(source.x) < 0.9f ? math::float3{1.0f, 0.0f, 0.0f}
                                                            : math::float3{0.0f, 1.0f, 0.0f});
    }
    auto rotation = math::rotation_axis_angle(axis, std::acos(cosine));
    if (rotation.has_value())
    {
        auto matrix = math::floatTransform{{}, *rotation.try_value()}.to_matrix();
        if (matrix.has_value())
        {
            return *matrix.try_value();
        }
    }
    return math::float4x4::identity();
}

/// @brief 脚の親子をたどり、骨長を変えずに腰・膝・足首を順番に補正する
[[nodiscard]] bool solve_feet(std::span<const std::int32_t> a_parents, const AnimationFeet &a_feet,
                              std::span<math::float4x4> a_pose)
{
    const auto position = [&](std::size_t a_joint)
    {
        const auto &row = a_pose[a_joint].values[3];
        return math::float3{row[0], row[1], row[2]};
    };
    const auto transformBranch = [&](std::size_t a_root, const math::float4x4 &a_delta)
    {
        std::array<bool, k_maxAnimationMaskJoints> included{};
        for (auto joint = a_root; joint < a_pose.size(); ++joint)
        {
            const auto parent = a_parents[joint];
            if (joint == a_root || (parent >= 0 && included[static_cast<std::size_t>(parent)]))
            {
                included[joint] = true;
                a_pose[joint] = a_pose[joint] * a_delta;
            }
        }
    };
    const auto rotateBranch = [&](std::size_t a_joint, std::size_t a_child, math::float3 a_goal)
    {
        const auto pivot = position(a_joint);
        auto rotation = align_direction(position(a_child) - pivot, a_goal - pivot);
        const auto shifted = math::transform_direction(pivot, rotation);
        if (shifted.has_value())
        {
            const auto offset = pivot - *shifted.try_value();
            rotation.values[3] = {offset.x, offset.y, offset.z, 1.0f};
            transformBranch(a_joint, rotation);
        }
    };
    float drop = 0.0f;
    std::array<math::float3, 2> goals{};
    for (std::size_t side = 0; side < a_feet.size(); ++side)
    {
        const auto &target = a_feet[side];
        if (target.ankle >= a_pose.size() || !(target.weight >= 0.0f && target.weight <= 1.0f))
        {
            return false;
        }
        const math::float3 offset{target.offset[0], target.offset[1], target.offset[2]};
        goals[side] = position(target.ankle) + offset * target.weight;
        drop = (std::min)(drop, offset.y * target.weight);
    }
    // 低い側の足に合わせて腰を下げ、反対の脚は膝を曲げて高さを吸収する
    if (a_feet[0].weight == 0.0f && a_feet[1].weight == 0.0f)
    {
        return true;
    }
    for (auto &matrix : a_pose)
    {
        matrix.values[3][1] += drop;
    }
    for (std::size_t side = 0; side < a_feet.size(); ++side)
    {
        const auto &target = a_feet[side];
        if (target.weight == 0.0f && drop == 0.0f)
        {
            continue;
        }
        const auto ankle = target.ankle;
        const auto knee = a_parents[ankle];
        if (knee < 0 || a_parents[knee] < 0)
        {
            return false;
        }
        const auto hip = static_cast<std::size_t>(a_parents[knee]);
        const auto start = position(hip);
        const auto upper = position(knee) - start;
        const auto lower = position(ankle) - position(knee);
        const auto a = math::length(upper);
        const auto b = math::length(lower);
        const auto direction = goals[side] - start;
        auto axis = math::normalize(direction);
        constexpr float k_epsilon = 1.0e-5f;
        if (!axis.has_value() || a <= k_epsilon || b <= k_epsilon)
        {
            continue;
        }
        // 到達範囲を超えた目標で膝を反転させない。一直線の脚にはモデル前方の曲げ方向を使う
        const auto &unit = *axis.try_value();
        const auto distance = std::clamp(math::length(direction), std::abs(a - b) + k_epsilon, a + b);
        const auto along = (a * a + distance * distance - b * b) / (2.0f * distance);
        const auto height = std::sqrt((std::max)(0.0f, a * a - along * along));
        auto bend = math::normalize(upper - unit * math::dot(unit, upper));
        if (!bend.has_value())
        {
            bend = math::normalize(math::cross(unit, math::float3{1.0f, 0.0f, 0.0f}));
        }
        if (!bend.has_value())
        {
            continue;
        }
        auto sole = a_pose[ankle];
        rotateBranch(hip, knee, start + unit * along + *bend.try_value() * height);
        rotateBranch(knee, ankle, start + unit * distance);
        const math::float3 up{0.0f, 1.0f, 0.0f};
        const math::float3 normal{target.normal[0], target.normal[1], target.normal[2]};
        sole = sole * align_direction(up, math::lerp(up, normal, target.weight));
        sole.values[3] = a_pose[ankle].values[3];
        auto inverse = math::inverse(a_pose[ankle]);
        if (inverse.has_value())
        {
            transformBranch(ankle, *inverse.try_value() * sole);
        }
    }
    return std::ranges::all_of(a_pose, [](const auto &a_matrix) { return math::is_finite(a_matrix); });
}

/// @brief ループ前後の端点を別々にサンプルし、次の区間の移動を前の区間の向きで合成する
[[nodiscard]] Result<math::floatTransform> track_delta(const SkinnedMeshData &a_skin, std::size_t a_joint,
    std::size_t a_clip, double a_before, double a_after, bool a_loop)
{
    using result = Result<math::floatTransform>;
    if (a_clip >= a_skin.clips.size() || a_joint >= a_skin.joints.size() ||
        a_joint >= a_skin.clips[a_clip].tracks.size() || !std::isfinite(a_before) ||
        !std::isfinite(a_after) || a_before < 0.0 || a_after < a_before)
    {
        return result::failure({ErrorCategory::InvalidArgument, "Animation.root_arguments"});
    }
    const auto &clip = a_skin.clips[a_clip];
    const auto &track = clip.tracks[a_joint];
    const auto duration = static_cast<double>(clip.durationSeconds);
    if (!std::isfinite(duration) || duration <= 0.0 ||
        !track.translationCurve.is_valid(track.translations.size()) || !track.rotationCurve.is_valid(track.rotations.size()))
    {
        return result::failure({ErrorCategory::InvalidArgument, "Animation.root_track"});
    }
    const auto evaluate = [&](double a_seconds, math::floatTransform &a_pose)
    {
        a_pose = a_skin.joints[a_joint].restPose;
        const auto time = static_cast<float>(a_seconds);
        return (track.translations.empty() || sample_curve(track.translations, track.translationCurve, time, a_pose.position)) &&
               (track.rotations.empty() || sample_curve(track.rotations, track.rotationCurve, time, a_pose.rotation));
    };
    math::floatTransform total;
    auto position = a_loop ? std::fmod(a_before, duration) : (std::min)(duration, a_before);
    double remaining = a_loop ? a_after - a_before : (std::min)(duration, a_after) - position;
    constexpr std::size_t k_maxSegments = 1025;
    for (std::size_t segment = 0; remaining > 0.0 && segment < k_maxSegments; ++segment)
    {
        const auto step = (std::min)(remaining, duration - position);
        math::floatTransform start;
        math::floatTransform end;
        if (!evaluate(position, start) || !evaluate(position + step, end))
        {
            return result::failure({ErrorCategory::InvalidArgument, "Animation.root_pose"});
        }
        const auto basis = total.rotation * math::conjugate(start.rotation);
        auto movement = math::rotate(basis, end.position - start.position);
        auto rotation = math::normalize(basis * end.rotation);
        if (!movement.has_value() || !rotation.has_value())
        {
            return result::failure({ErrorCategory::InvalidArgument, "Animation.root_rotation"});
        }
        total.position = total.position + *movement.try_value();
        total.rotation = *rotation.try_value();
        remaining -= step;
        position = 0.0;
    }
    if (remaining > 0.0 || !math::is_finite(total.position))
    {
        return result::failure({ErrorCategory::InvalidArgument, "Animation.root_distance"});
    }
    return result::success(total);
}
} // namespace

Result<math::floatTransform> root_motion_delta(const SkinnedMeshData &a_skin, const AnimationPlaybackFrame &a_frame,
                                               double a_previousSeconds, double a_seconds)
{
    using result = Result<math::floatTransform>;
    if (!is_valid_animation_frame(a_frame) || !a_frame.motion.extractedRoot ||
        !std::isfinite(a_previousSeconds) || !std::isfinite(a_seconds) ||
        a_previousSeconds < 0.0 || a_seconds < a_previousSeconds)
    {
        return result::failure({ErrorCategory::InvalidArgument, "Animation.root_frame"});
    }
    const auto &motion = a_frame.motion;
    const auto &playback = a_frame.playback;
    const auto delta = [&](std::size_t a_clip, double a_origin, double a_speed, bool a_loop,
                           const std::shared_ptr<const AnimationBlendSamples> &a_blend)
    {
        const auto start = a_origin + a_previousSeconds * a_speed;
        const auto end = a_origin + a_seconds * a_speed;
        if (a_blend)
        {
            // 各 Clip の同じ歩行位相の移動量を、姿勢と同じ順序・重みで合成する
            if (a_clip >= a_skin.clips.size() || !(a_skin.clips[a_clip].durationSeconds > 0.0f))
            {
                return result::failure({ErrorCategory::InvalidArgument, "Animation.root_reference_clip"});
            }
            math::floatTransform combined;
            double sum = 0.0;
            for (const auto &point : *a_blend)
            {
                if (point.clip >= a_skin.clips.size())
                {
                    return result::failure({ErrorCategory::InvalidArgument, "Animation.root_blend_clip"});
                }
                const double ratio = static_cast<double>(a_skin.clips[point.clip].durationSeconds) /
                                     a_skin.clips[a_clip].durationSeconds;
                auto step = track_delta(a_skin, *motion.extractedRoot, point.clip, start * ratio, end * ratio, a_loop);
                if (!step.has_value())
                {
                    return step;
                }
                if (sum > 0.0)
                {
                    const auto weight = static_cast<float>(point.weight / (sum + point.weight));
                    auto mixed = math::interpolate(combined, *step.try_value(), weight);
                    if (!mixed.has_value())
                    {
                        return mixed;
                    }
                    combined = mixed.take_value();
                }
                else
                {
                    combined = step.take_value();
                }
                sum += point.weight;
            }
            return result::success(combined);
        }
        auto change = track_delta(a_skin, *motion.extractedRoot, a_clip, start, end, a_loop);
        if (!change.has_value() || motion.runWeight == 0.0f || motion.walkClip != a_clip)
        {
            return change;
        }
        if (motion.runClip >= a_skin.clips.size())
        {
            return result::failure({ErrorCategory::InvalidArgument, "Animation.root_run_clip"});
        }
        const double ratio = static_cast<double>(a_skin.clips[motion.runClip].durationSeconds) /
                             a_skin.clips[a_clip].durationSeconds;
        auto run = track_delta(a_skin, *motion.extractedRoot, motion.runClip, start * ratio, end * ratio, a_loop);
        if (!run.has_value())
        {
            return run;
        }
        return math::interpolate(*change.try_value(), *run.try_value(), motion.runWeight);
    };
    auto movement = delta(playback.clip, playback.startSeconds, playback.speed, playback.isLooping, motion.blend);
    if (!movement.has_value() || !playback.fromClip || a_previousSeconds >= playback.transitionSeconds)
    {
        return movement;
    }
    // 絶対座標を混ぜると原点の違いで飛ぶため、区間の移動量を遷移比の平均で混ぜる
    const auto old = a_frame.hasRuntimeTransition;
    auto previous = a_frame.interruptedPose ? result::success(math::floatTransform{}) :
        delta(*playback.fromClip, old ? a_frame.fromStartSeconds : playback.startSeconds,
              old ? a_frame.fromSpeed : playback.speed, old ? a_frame.fromLoops : playback.isLooping, motion.fromBlend);
    if (!previous.has_value())
    {
        return previous;
    }
    const auto average = static_cast<float>((a_previousSeconds + a_seconds) * 0.5 / playback.transitionSeconds);
    return math::interpolate(*previous.try_value(), *movement.try_value(), (std::min)(1.0f, average));
}

struct SkeletalAnimation::State final
{
    ozz::unique_ptr<ozz::animation::Skeleton> skeleton;
    std::vector<ozz::unique_ptr<ozz::animation::Animation>> clips;
    std::vector<std::vector<CurveTrack>> curves;
    std::vector<std::size_t> sourceIndices;
    std::vector<std::int32_t> parents;
    ozz::animation::SamplingJob::Context sampling;
    ozz::animation::SamplingJob::Context transitionSampling;
    std::vector<ozz::math::SoaTransform> localPose;
    std::vector<ozz::math::SoaTransform> fromPose;
    std::vector<ozz::math::SoaTransform> blendedPose;
    std::vector<ozz::math::SoaTransform> interruptPose;
    std::vector<ozz::math::SoaTransform> runPose;
    std::vector<ozz::math::SoaTransform> stridePose;
    std::vector<ozz::math::SimdFloat4> baseWeights;
    std::vector<ozz::math::SimdFloat4> layerWeights;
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
        for (const auto &joint : a_joints)
        {
            state->parents.push_back(joint.parent);
        }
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
            auto &curves = state->curves.emplace_back();
            for (std::size_t joint = 0; joint < state->sourceIndices.size(); ++joint)
            {
                const auto &track = clip.tracks[state->sourceIndices[joint]];
                if (track.has_custom_curve())
                {
                    curves.push_back({joint, track});
                }
            }
            state->clips.push_back(std::move(compiled));
        }

        state->sampling.Resize(state->skeleton->num_joints());
        state->transitionSampling.Resize(state->skeleton->num_joints());
        state->localPose.resize(static_cast<std::size_t>(state->skeleton->num_soa_joints()));
        state->fromPose.resize(state->localPose.size());
        state->blendedPose.resize(state->localPose.size());
        state->interruptPose.resize(state->localPose.size());
        state->runPose.resize(state->localPose.size());
        state->stridePose.resize(state->localPose.size());
        state->baseWeights.resize(state->localPose.size());
        state->layerWeights.resize(state->localPose.size());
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
                                       std::optional<AnimationTransitionSample> a_transition,
                                       std::span<const AnimationLayer> a_layers, double a_layerSeconds,
                                       AnimationMotion a_motion)
{
    auto &state = *m_state;
    if (a_clipIndex >= state.clips.size() || !std::isfinite(a_timeSeconds) ||
        !is_valid_animation_blend(a_motion.blend) || !is_valid_animation_blend(a_motion.fromBlend) ||
        !(a_motion.runWeight >= 0.0f && a_motion.runWeight <= 1.0f) ||
        (a_motion.runWeight > 0.0f && (a_motion.walkClip >= state.clips.size() || a_motion.runClip >= state.clips.size())) ||
        (a_motion.actionLayer && (*a_motion.actionLayer >= a_layers.size() ||
                                 !a_layers[*a_motion.actionLayer].isTriggered ||
                                 !std::isfinite(a_motion.actionSeconds) || a_motion.actionSeconds < 0.0)) ||
        !(a_layerSeconds >= 0.0 && a_layerSeconds <= 2.0e12) || a_layers.size() > k_maxAnimationLayers ||
        a_modelMatrices.size() != state.sourceIndices.size() || (a_transition &&
            (a_transition->fromClip >= state.clips.size() || !std::isfinite(a_transition->fromTimeSeconds) ||
             !(a_transition->weight >= 0.0f && a_transition->weight <= 1.0f))))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.sample_arguments"});
    }

    const auto sampleClip = [&state](std::size_t a_index, float a_time,
                                     ozz::animation::SamplingJob::Context &a_context,
                                     std::vector<ozz::math::SoaTransform> &a_pose)
    {
        const auto *clip = state.clips[a_index].get();
        ozz::animation::SamplingJob sampling;
        sampling.animation = clip;
        sampling.context = &a_context;
        sampling.ratio = std::clamp(a_time, 0.0f, clip->duration()) / clip->duration();
        sampling.output = {a_pose.data(), a_pose.size()};
        if (!sampling.Run())
        {
            return false;
        }
        for (const auto &curve : state.curves[a_index])
        {
            if (!curve.apply(a_time, a_pose[curve.joint / 4]))
            {
                return false;
            }
        }
        return true;
    };
    const auto blendPoses = [&state](const auto &a_from, const auto &a_to, float a_weight, auto &a_output)
    {
        // Joint の Local TRS を先に混ぜ、骨格の親子関係を保つ
        std::array<ozz::animation::BlendingJob::Layer, 2> layers;
        layers[0].weight = 1.0f - a_weight;
        layers[0].transform = {a_from.data(), a_from.size()};
        layers[1].weight = a_weight;
        layers[1].transform = {a_to.data(), a_to.size()};
        ozz::animation::BlendingJob blend;
        blend.layers = {layers.data(), layers.size()};
        blend.rest_pose = state.skeleton->joint_rest_poses();
        blend.output = {a_output.data(), a_output.size()};
        return blend.Run();
    };
    const auto runSampling = [&](std::size_t a_index, float a_time, auto &a_context, auto &a_pose,
                                 const std::shared_ptr<const AnimationBlendSamples> &a_blend)
    {
        if (a_blend)
        {
            // 基準の Clip 時刻を正規化し、長さの異なる全方向の姿勢を同じ位相で評価する。
            // 上書き・加算 Layer や IK は合成したベース姿勢に一度だけ適用する
            const auto duration = state.clips[a_index]->duration();
            const auto phase = std::clamp(a_time, 0.0f, duration) / duration;
            double sum = 0.0;
            for (const auto &point : *a_blend)
            {
                if (point.clip >= state.clips.size() ||
                    !sampleClip(point.clip, phase * state.clips[point.clip]->duration(), a_context,
                                sum == 0.0 ? a_pose : state.runPose))
                {
                    return false;
                }
                if (sum > 0.0)
                {
                    const auto weight = static_cast<float>(point.weight / (sum + point.weight));
                    if (!blendPoses(a_pose, state.runPose, weight, state.stridePose))
                    {
                        return false;
                    }
                    a_pose.swap(state.stridePose);
                }
                sum += point.weight;
            }
            return true;
        }
        if (!sampleClip(a_index, a_time, a_context, a_pose))
        {
            return false;
        }
        if (a_index == a_motion.walkClip && a_motion.runWeight > 0.0f)
        {
            // 歩行周期の進捗率を共有し、異なる長さの走行 Clip でも同じ足の位相を混ぜる
            const auto phase = a_time / state.clips[a_index]->duration();
            const auto runTime = phase * state.clips[a_motion.runClip]->duration();
            if (!sampleClip(a_motion.runClip, runTime, state.transitionSampling, state.runPose) ||
                !blendPoses(a_pose, state.runPose, a_motion.runWeight, state.stridePose))
            {
                return false;
            }
            a_pose.swap(state.stridePose);
        }
        return true;
    };
    if (!runSampling(a_clipIndex, a_timeSeconds, state.sampling, state.localPose, a_motion.blend))
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Animation.sample_pose"});
    }

    const auto *localPose = &state.localPose;
    if (a_transition && a_transition->weight < 1.0f)
    {
        auto *source = &state.fromPose;
        const auto steps = a_transition->interruptedPose;
        if (steps.empty())
        {
            if (!runSampling(a_transition->fromClip, a_transition->fromTimeSeconds,
                             state.transitionSampling, *source, a_motion.fromBlend))
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Animation.sample_transition"});
            }
        }
        else
        {
            if (!is_valid_pose_sequence(steps))
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.interrupt_sequence"});
            }
            // 過去の遷移を古い順に復元する。回転の補間は結合順を変えない
            for (std::size_t index = 0; index < steps.size(); ++index)
            {
                const auto &step = steps[index];
                if (step.clip >= state.clips.size())
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.interrupt_clip"});
                }
                const auto duration = static_cast<double>(state.clips[step.clip]->duration());
                const auto time = step.isLooping ? std::fmod(step.seconds, duration) : (std::min)(step.seconds, duration);
                if (!runSampling(step.clip, static_cast<float>(time), state.transitionSampling,
                                 index == 0 ? *source : state.blendedPose, step.blend))
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "Animation.interrupt_sample"});
                }
                if (index > 0)
                {
                    auto *output = source == &state.fromPose ? &state.interruptPose : &state.fromPose;
                    if (!blendPoses(*source, state.blendedPose, step.weight, *output))
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "Animation.interrupt_blend"});
                    }
                    source = output;
                }
            }
        }
        if (!blendPoses(*source, state.localPose, a_transition->weight, state.blendedPose))
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Animation.blend_pose"});
        }
        localPose = &state.blendedPose;
    }

    // 後に置いた Layer を優先する。Mask は元データの Joint 順から ozz の深さ優先順に直す
    for (std::size_t index = 0; index < a_layers.size(); ++index)
    {
        const auto &layer = a_layers[index];
        if (layer.isTriggered && a_motion.actionLayer != index)
        {
            continue;
        }
        if (!is_valid_animation_layer(layer) || layer.clip >= state.clips.size() ||
            (!layer.mask.empty() && layer.mask.size() != state.sourceIndices.size()))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.layer_skeleton"});
        }
        const auto duration = state.clips[layer.clip]->duration();
        const auto position = layer.isTriggered ? a_motion.actionSeconds : layer.startSeconds + a_layerSeconds * layer.speed;
        const auto seconds = static_cast<float>(layer.isLooping ? std::fmod(position, duration) : position);
        if (layer.weight == 0.0f || seconds >= duration)
        {
            continue;
        }
        float weight = layer.weight;
        if (!layer.isLooping && layer.fadeSeconds > 0.0f)
        {
            weight *= (std::min)(1.0f, (std::min)(seconds, duration - seconds) / layer.fadeSeconds);
        }
        if (weight == 0.0f)
        {
            continue;
        }
        if (!sampleClip(layer.clip, seconds, state.transitionSampling, state.fromPose))
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Animation.sample_layer"});
        }
        const auto rest = state.skeleton->joint_rest_poses();
        for (std::size_t block = 0; block < state.fromPose.size(); ++block)
        {
            std::array<float, 4> weights{};
            for (std::size_t lane = 0; lane < weights.size(); ++lane)
            {
                const auto joint = block * weights.size() + lane;
                if (joint < state.sourceIndices.size())
                {
                    weights[lane] = weight * (layer.mask.empty() ? 1.0f : layer.mask[state.sourceIndices[joint]]);
                }
            }
            state.layerWeights[block] = ozz::math::simd_float4::LoadPtrU(weights.data());
            state.baseWeights[block] = ozz::math::simd_float4::one() - state.layerWeights[block];
            if (layer.isAdditive)
            {
                // 参照姿勢は Cook 済みの Rest Pose。回転は局所の差、拡縮は比率で加算する
                auto &pose = state.fromPose[block];
                pose.translation = pose.translation - rest[block].translation;
                pose.rotation = ozz::math::Conjugate(rest[block].rotation) * pose.rotation;
                const auto ratio = [](ozz::math::SimdFloat4 a_value, ozz::math::SimdFloat4 a_rest)
                {
                    // 基準が 0 の軸は比率が未定義のため、元の拡縮を保持する
                    const auto zero = ozz::math::CmpEq(a_rest, ozz::math::simd_float4::zero());
                    const auto one = ozz::math::simd_float4::one();
                    return ozz::math::Select(zero, one, a_value) / ozz::math::Select(zero, one, a_rest);
                };
                pose.scale = {ratio(pose.scale.x, rest[block].scale.x), ratio(pose.scale.y, rest[block].scale.y),
                              ratio(pose.scale.z, rest[block].scale.z)};
            }
        }
        std::array<ozz::animation::BlendingJob::Layer, 2> layers;
        layers[0].weight = 1.0f;
        layers[0].transform = {localPose->data(), localPose->size()};
        layers[1].weight = 1.0f;
        layers[1].transform = {state.fromPose.data(), state.fromPose.size()};
        layers[1].joint_weights = {state.layerWeights.data(), state.layerWeights.size()};
        ozz::animation::BlendingJob blend;
        if (layer.isAdditive)
        {
            blend.layers = {layers.data(), 1};
            blend.additive_layers = {layers.data() + 1, 1};
        }
        else
        {
            layers[0].joint_weights = {state.baseWeights.data(), state.baseWeights.size()};
            blend.layers = {layers.data(), layers.size()};
        }
        auto &output = localPose == &state.localPose ? state.blendedPose : state.localPose;
        blend.rest_pose = rest;
        blend.output = {output.data(), output.size()};
        if (!blend.Run())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Animation.blend_layer"});
        }
        localPose = &output;
    }

    if (a_motion.extractedRoot)
    {
        // 動かした分を描画で重ねない。上半身 Layer の後で移動 Joint だけを基準姿勢へ戻す
        const auto found = std::ranges::find(state.sourceIndices, *a_motion.extractedRoot);
        if (found == state.sourceIndices.end())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.root_joint"});
        }
        const auto joint = static_cast<std::size_t>(found - state.sourceIndices.begin());
        const auto lane = static_cast<int>(joint % 4);
        const auto &rest = state.skeleton->joint_rest_poses()[joint / 4];
        auto &pose = (localPose == &state.localPose ? state.localPose : state.blendedPose)[joint / 4];
        const auto restore = [lane](ozz::math::SimdFloat4 &a_axis, ozz::math::SimdFloat4 a_reference)
        {
            std::array<float, 4> values{};
            ozz::math::StorePtrU(a_reference, values.data());
            a_axis = ozz::math::SetI(a_axis, ozz::math::simd_float4::Load1(values[lane]), lane);
        };
        restore(pose.translation.x, rest.translation.x);
        restore(pose.translation.y, rest.translation.y);
        restore(pose.translation.z, rest.translation.z);
        restore(pose.rotation.x, rest.rotation.x);
        restore(pose.rotation.y, rest.rotation.y);
        restore(pose.rotation.z, rest.rotation.z);
        restore(pose.rotation.w, rest.rotation.w);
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
    if (a_motion.feet && !solve_feet(state.parents, *a_motion.feet, state.convertedPose))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Animation.foot_chain"});
    }
    std::ranges::copy(state.convertedPose, a_modelMatrices.begin());
    return Result<void>::success();
}
} // namespace cue

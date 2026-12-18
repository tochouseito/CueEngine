#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <Math/Transform.h>

namespace cue
{
/// @brief 親より後ろに置く Joint。逆バインド行列は Mesh の基準頂点を Joint 座標へ移す
struct SkeletalJointDesc final
{
    std::string name;
    std::int32_t parent = -1;
    math::floatTransform restPose;
    math::float4x4 inverseBind{};
};

/// @brief Clip 開始を原点とした秒数と、親から見た値
template <typename T> struct AnimationKey final
{
    float timeSeconds = 0.0f;
    T value{};
};

/// @brief 未指定の成分は Joint の基準姿勢を使う
struct AnimationTrackDesc final
{
    std::vector<AnimationKey<math::float3>> translations;
    std::vector<AnimationKey<math::floatQuaternion>> rotations;
    std::vector<AnimationKey<math::float3>> scales;
};

/// @brief Skeleton と同じ順に Track を所有する。再生位置は含まない
struct AnimationClipDesc final
{
    std::string name;
    float durationSeconds = 0.0f;
    std::vector<AnimationTrackDesc> tracks;
};

/// @brief 最大 4 Joint の影響。重みの合計は 1 で、各番号は Skeleton 内の位置
struct SkinVertex final
{
    std::array<std::uint16_t, 4> joints{};
    std::array<float, 4> weights{};
};

/// @brief 基準頂点の順序と Bone 階層に対応する不変の Asset 入力
struct SkinnedMeshData final
{
    std::vector<SkeletalJointDesc> joints;
    std::vector<AnimationClipDesc> clips;
    std::vector<SkinVertex> vertices;
};
} // namespace cue

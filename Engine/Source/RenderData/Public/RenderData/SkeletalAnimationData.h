#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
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

/// @brief ボーンの順序が変わる再取り込みでも名前で対応関係を維持する
struct AnimationJointBinding final
{
    std::string source;
    std::string target;
};

/// @brief 変換元の Asset と両モデルの基準姿勢を結ぶ編集情報。製品には変換済み Clip のみを渡す
struct AnimationRetarget final
{
    std::string sourceModel;
    std::vector<AnimationJointBinding> joints;
    float translationScale = 1.0f;
    math::float3 axisDegrees{};
};

/// @brief Clip 開始を原点とした秒数と、親から見た値
template <typename T> struct AnimationKey final
{
    float timeSeconds = 0.0f;
    T value{};
};

/// @brief GLB の Channel ごとの補間方法。旧 Model ではすべて Linear
enum class AnimationInterpolation : std::uint32_t
{
    Linear,
    Step,
    CubicSpline
};

/// @brief 秒を単位とする微分値。Quaternion の接線は回転ではなく 4 成分の微分値
template <typename T> struct AnimationTangents final
{
    T incoming;
    T outgoing;
};

/// @brief Linear と Step では接線用の要素を確保しない
template <typename T> struct AnimationCurve final
{
    AnimationInterpolation interpolation = AnimationInterpolation::Linear;
    std::vector<AnimationTangents<T>> tangents;

    /// @brief 直列化と再生で同じ Key 数と接線の条件を適用する
    [[nodiscard]] bool is_valid(std::size_t a_count) const noexcept
    {
        switch (interpolation)
        {
        case AnimationInterpolation::Linear:
            return tangents.empty();
        case AnimationInterpolation::Step:
            return a_count != 0 && tangents.empty();
        case AnimationInterpolation::CubicSpline:
            return a_count >= 2 && tangents.size() == a_count &&
                   std::ranges::all_of(tangents, [](const AnimationTangents<T> &a_pair)
                                      { return math::is_finite(a_pair.incoming) && math::is_finite(a_pair.outgoing); });
        }
        return false;
    }
};

/// @brief 未指定の成分は Joint の基準姿勢を使う
struct AnimationTrackDesc final
{
    std::vector<AnimationKey<math::float3>> translations;
    std::vector<AnimationKey<math::floatQuaternion>> rotations;
    std::vector<AnimationKey<math::float3>> scales;
    AnimationCurve<math::float3> translationCurve;
    AnimationCurve<math::floatQuaternion> rotationCurve;
    AnimationCurve<math::float3> scaleCurve;

    /// @brief サンプリング時に追加評価が必要な Track を判定する
    [[nodiscard]] bool has_custom_curve() const noexcept
    {
        return translationCurve.interpolation != AnimationInterpolation::Linear ||
               rotationCurve.interpolation != AnimationInterpolation::Linear ||
               scaleCurve.interpolation != AnimationInterpolation::Linear;
    }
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

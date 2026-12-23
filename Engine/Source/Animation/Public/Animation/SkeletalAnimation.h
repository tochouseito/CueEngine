#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>

#include <Foundation/Result.h>
#include <RenderData/AnimationPlayback.h>
#include <RenderData/SkeletalAnimationData.h>

namespace cue
{
/// @brief 選択した Joint の移動と回転を Update 区間の差分として返す。ループする区間は境界で分割する
[[nodiscard]] Result<math::floatTransform> root_motion_delta(const SkinnedMeshData &a_skin,
    const AnimationPlaybackFrame &a_frame, double a_previousSeconds, double a_seconds);

/// @brief 別 Clip の姿勢を現在の姿勢へ寄せる比率。0 は遷移元、1 は遷移先を表す
struct AnimationTransitionSample final
{
    std::size_t fromClip;
    float fromTimeSeconds;
    float weight;
    // 呼出中だけ借用する。割込み時は単一の遷移元に代えて直前の合成姿勢を復元する
    std::span<const AnimationPoseStep> interruptedPose;
};

/// @brief 骨格と圧縮済み Clip を所有し、一つの再生経路で Scratch を再利用する
/// 同じ Instance の sample は呼出側で直列化する。別 Instance の再生状態は独立する
class SkeletalAnimation final
{
    struct State;

public:
    class ConstructionKey final
    {
    public:
        ConstructionKey(ConstructionKey &&) = default;

    private:
        friend class SkeletalAnimation;
        ConstructionKey() = default;
    };

    /// @brief create で検証と変換が完了した状態を受け取る
    SkeletalAnimation(ConstructionKey, std::unique_ptr<State> a_state) noexcept;

    /// @brief Clip と姿勢計算に使った Scratch をまとめて解放する
    ~SkeletalAnimation();

    /// @brief 親が子より前の骨格と同順の Track を検証し、ライブラリ内部形式に変換する
    /// 入力は呼出中だけ借りる。変換中の状態は失敗時に公開しない
    [[nodiscard]] static Result<std::unique_ptr<SkeletalAnimation>> create(
        std::span<const SkeletalJointDesc> a_joints, std::span<const AnimationClipDesc> a_clips);

    /// @brief 指定秒の姿勢を元の骨格順と Cue の行 Vector 規約で返す
    /// 時刻は Clip の端に丸める。ループの判断は呼出側が行う。失敗時は出力を変更しない
    [[nodiscard]] Result<void> sample(std::size_t a_clipIndex, float a_timeSeconds,
                                      std::span<math::float4x4> a_modelMatrices,
                                      std::optional<AnimationTransitionSample> a_transition = {},
                                      std::span<const AnimationLayer> a_layers = {}, double a_layerSeconds = 0.0,
                                      AnimationMotion a_motion = {});

private:
    std::unique_ptr<State> m_state;
};
} // namespace cue

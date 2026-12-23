#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace cue
{
/// @brief Clip 上の通過通知。0 は未設定として使わず、同じ時刻は定義順に通知する
struct AnimationMarker final
{
    std::uint16_t clip = 0;
    float seconds = 0.0f;
    std::uint16_t eventId = 1;

    /// @brief 永続化した設定を比較する
    [[nodiscard]] bool operator==(const AnimationMarker &) const noexcept = default;
};

inline constexpr std::size_t k_maxAnimationMarkers = 512;

/// @brief 破損した時刻や未設定の番号を保存前および実行前に拒否する
[[nodiscard]] inline bool is_valid_animation_markers(std::span<const AnimationMarker> a_markers) noexcept
{
    return a_markers.size() <= k_maxAnimationMarkers && std::ranges::all_of(a_markers, [](const AnimationMarker &a_marker)
    {
        return a_marker.eventId != 0 && std::isfinite(a_marker.seconds) && a_marker.seconds >= 0.0f;
    });
}

/// @brief 元の Joint 順で適用量を保持する。空の Mask は全身を表す
struct AnimationLayer final
{
    std::uint16_t clip = 0;
    float startSeconds = 0.0f;
    float speed = 1.0f;
    float weight = 1.0f;
    bool isLooping = true;
    bool isAdditive = false;
    std::vector<float> mask;
    // 単発はこの秒数でベース姿勢から出入りして、再生後に姿勢を残さない
    float fadeSeconds = 0.1f;
    // Script 起動の単発 Layer は play_animation の非ループ指定を受けたときだけ有効になる
    bool isTriggered = false;
    bool canInterrupt = true;
    std::uint16_t priority = 0;

    /// @brief Mask も含めて比較し、同値の編集を履歴に加えない
    [[nodiscard]] bool operator==(const AnimationLayer &) const noexcept = default;
};

// 外部ファイルと Play 通信の両方で、制御不能なメモリ消費を防ぐ
inline constexpr std::size_t k_maxAnimationLayers = 32;
inline constexpr std::size_t k_maxAnimationMaskJoints = 1024;
using AnimationLayers = std::vector<AnimationLayer>;

/// @brief 境界のなじませ方は Joint ごとの 0 から 1 の影響度で指定する
[[nodiscard]] inline bool is_valid_animation_layer(const AnimationLayer &a_layer) noexcept
{
    return (!a_layer.isTriggered || !a_layer.isLooping) &&
           std::isfinite(a_layer.startSeconds) && a_layer.startSeconds >= 0.0f &&
           a_layer.speed >= 0.0f && a_layer.speed <= 16.0f && a_layer.weight >= 0.0f && a_layer.weight <= 1.0f &&
           std::isfinite(a_layer.fadeSeconds) && a_layer.fadeSeconds >= 0.0f &&
           a_layer.mask.size() <= k_maxAnimationMaskJoints &&
           std::ranges::all_of(a_layer.mask, [](float a_weight) { return a_weight >= 0.0f && a_weight <= 1.0f; });
}

/// @brief 参照 Joint は元の並びで保存する。足首の親を膝、さらに親を股関節として扱う
struct AnimationRig final
{
    std::optional<std::uint16_t> rootMotion;
    std::optional<std::array<std::uint16_t, 2>> ankles;
    float stepHeight = 0.3f;
    float soleHeight = 0.08f;
    float fadeSeconds = 0.12f;
    float maxSlopeDegrees = 45.0f;

    /// @brief 同じモデルのリグ設定を比較する
    [[nodiscard]] bool operator==(const AnimationRig &) const noexcept = default;
};

/// @brief 処理できない骨の組や地面検出の非有限値を事前に拒否する
[[nodiscard]] inline bool is_valid_animation_rig(const AnimationRig &a_rig) noexcept
{
    return (a_rig.rootMotion || a_rig.ankles) &&
           (!a_rig.rootMotion || *a_rig.rootMotion < k_maxAnimationMaskJoints) &&
           (!a_rig.ankles || ((*a_rig.ankles)[0] != (*a_rig.ankles)[1] &&
                             (*a_rig.ankles)[0] < k_maxAnimationMaskJoints &&
                             (*a_rig.ankles)[1] < k_maxAnimationMaskJoints)) &&
           a_rig.stepHeight > 0.0f && a_rig.stepHeight <= 10.0f &&
           a_rig.soleHeight >= 0.0f && a_rig.soleHeight <= 10.0f &&
           a_rig.fadeSeconds >= 0.0f && a_rig.fadeSeconds <= 60.0f &&
           a_rig.maxSlopeDegrees >= 0.0f && a_rig.maxSlopeDegrees <= 89.0f;
}

/// @brief 接地補正は物理更新後のモデル空間で確定し、View ごとに Ray を飛ばさない
struct AnimationFootTarget final
{
    std::uint16_t ankle = 0;
    std::array<float, 3> offset{};
    std::array<float, 3> normal{0.0f, 1.0f, 0.0f};
    float weight = 0.0f;
};
using AnimationFeet = std::array<AnimationFootTarget, 2>;

/// @brief Mesh を持つ Object ごとの再生設定。Clip 開始位置は秒、速度は等速を 1 とする
struct AnimationPlayback final
{
    std::uint16_t clip = 0;
    float startSeconds = 0.0f;
    float speed = 1.0f;
    bool isPlaying = true;
    bool isLooping = true;
    std::optional<std::uint16_t> fromClip;
    float transitionSeconds = 0.0f;
    // Snapshot では読み取り専用の Mask を共有し、毎フレームの全 Joint コピーを避ける
    std::shared_ptr<const AnimationLayers> layers;
    std::shared_ptr<const AnimationRig> rig;

    /// @brief 変更がなければ Editor の履歴を増やさない
    [[nodiscard]] bool operator==(const AnimationPlayback &a_other) const noexcept
    {
        return clip == a_other.clip && startSeconds == a_other.startSeconds && speed == a_other.speed &&
               isPlaying == a_other.isPlaying && isLooping == a_other.isLooping && fromClip == a_other.fromClip &&
               transitionSeconds == a_other.transitionSeconds &&
               (rig == a_other.rig || (rig && a_other.rig && *rig == *a_other.rig)) &&
               (layers == a_other.layers || (layers && a_other.layers && *layers == *a_other.layers));
    }
};

/// @brief 保存形式・実行・Play IPC のいずれでも同じ再生範囲を守る
[[nodiscard]] inline bool is_valid_animation_playback(const AnimationPlayback &a_value) noexcept
{
    return std::isfinite(a_value.startSeconds) && a_value.startSeconds >= 0.0f &&
           a_value.speed >= 0.0f && a_value.speed <= 16.0f &&
           std::isfinite(a_value.transitionSeconds) && a_value.transitionSeconds >= 0.0f &&
           (a_value.fromClip.has_value() || a_value.transitionSeconds == 0.0f) &&
           (!a_value.rig || is_valid_animation_rig(*a_value.rig)) &&
           (!a_value.layers || (!a_value.layers->empty() && a_value.layers->size() <= k_maxAnimationLayers &&
                               std::ranges::all_of(*a_value.layers, is_valid_animation_layer)));
}

/// @brief 移動速度で Idle・Walk・Run を選ぶ Object 固有の設定
struct AnimationLocomotion final
{
    std::array<std::uint16_t, 3> clips{0, 1, 2};
    float walkSpeed = 0.1f;
    float runSpeed = 3.0f;
    float blendSeconds = 0.2f;
    bool synchronizeStride = false;

    /// @brief 同値の編集を Undo 履歴に追加しない
    [[nodiscard]] bool operator==(const AnimationLocomotion &) const noexcept = default;
};

/// @brief 入力がちょうどしきい値と等しいときは速い方の状態へ移る
[[nodiscard]] inline bool is_valid_animation_locomotion(const AnimationLocomotion &a_value) noexcept
{
    return a_value.walkSpeed > 0.0f && a_value.runSpeed > a_value.walkSpeed &&
           std::isfinite(a_value.runSpeed) && std::isfinite(a_value.blendSeconds) && a_value.blendSeconds >= 0.0f;
}

/// @brief 割込み直前の姿勢を再現するためのサンプル。最初の Clip に残りを順番に混ぜる
struct AnimationPoseStep final
{
    std::uint16_t clip;
    double seconds;
    bool isLooping;
    float weight;
};

using AnimationPoseSequence = std::vector<AnimationPoseStep>;
inline constexpr std::size_t k_maxAnimationPoseSteps = 32;

/// @brief 破損した通信データによる非有限の姿勢や過大な再サンプリングを防ぐ
[[nodiscard]] inline bool is_valid_pose_sequence(std::span<const AnimationPoseStep> a_steps) noexcept
{
    return a_steps.size() <= k_maxAnimationPoseSteps &&
           std::ranges::all_of(a_steps, [](const AnimationPoseStep &a_step)
           {
               return std::isfinite(a_step.seconds) && a_step.seconds >= 0.0 &&
                      a_step.weight >= 0.0f && a_step.weight <= 1.0f;
           });
}

/// @brief 移動の位相と単発 Layer の時刻を同一 Frame の全 View へ渡す
struct AnimationMotion final
{
    std::uint16_t walkClip = 0;
    std::uint16_t runClip = 0;
    float runWeight = 0.0f;
    std::optional<std::uint16_t> actionLayer;
    double actionSeconds = 0.0;
    std::optional<std::uint16_t> extractedRoot;
    std::shared_ptr<const AnimationFeet> feet;

    /// @brief 同じ時刻・Layer・移動比率の Palette だけを共有する
    [[nodiscard]] auto operator<=>(const AnimationMotion &) const noexcept = default;
};

/// @brief Update が確定した Object の経過時間と再生設定を二つの View へ渡す
struct AnimationPlaybackFrame final
{
    AnimationPlayback playback;
    double elapsedSeconds = 0.0;
    // Runtime からの遷移だけが、切り替え前の姿勢から Clip の時間を連続させる
    double fromStartSeconds = 0.0;
    float fromSpeed = 0.0f;
    bool hasRuntimeTransition = false;
    bool fromLoops = true;
    // ベース Clip の切替時も Layer は前の位置から再生を続ける
    double layerOffsetSeconds = 0.0;
    std::shared_ptr<const AnimationPoseSequence> interruptedPose;
    AnimationMotion motion;
};

/// @brief Frame 変換時の非有限値や、再生速度との乗算での Overflow を防ぐ
[[nodiscard]] inline bool is_valid_animation_frame(const AnimationPlaybackFrame &a_frame) noexcept
{
    if (a_frame.motion.feet)
    {
        for (const auto &target : *a_frame.motion.feet)
        {
            const auto finite = [](float a_value) { return std::isfinite(a_value); };
            if (!(target.weight >= 0.0f && target.weight <= 1.0f) || target.ankle >= k_maxAnimationMaskJoints ||
                !std::ranges::all_of(target.offset, finite) || !std::ranges::all_of(target.normal, finite))
            {
                return false;
            }
        }
    }
    return is_valid_animation_playback(a_frame.playback) &&
           (!a_frame.motion.extractedRoot || *a_frame.motion.extractedRoot < k_maxAnimationMaskJoints) &&
           a_frame.motion.runWeight >= 0.0f && a_frame.motion.runWeight <= 1.0f &&
           a_frame.motion.actionSeconds >= 0.0 && std::isfinite(a_frame.motion.actionSeconds) &&
           (!a_frame.motion.actionLayer ||
            (a_frame.playback.layers && *a_frame.motion.actionLayer < a_frame.playback.layers->size() &&
             (*a_frame.playback.layers)[*a_frame.motion.actionLayer].isTriggered)) &&
           (!a_frame.interruptedPose || (a_frame.playback.fromClip && !a_frame.interruptedPose->empty() &&
                                         is_valid_pose_sequence(*a_frame.interruptedPose))) &&
           a_frame.layerOffsetSeconds >= 0.0 && a_frame.layerOffsetSeconds <= 1.0e12 &&
           a_frame.elapsedSeconds >= 0.0 && a_frame.elapsedSeconds <= 1.0e12 &&
           std::isfinite(a_frame.fromStartSeconds) && a_frame.fromStartSeconds >= 0.0 &&
           a_frame.fromSpeed >= 0.0f && a_frame.fromSpeed <= 16.0f;
}
} // namespace cue

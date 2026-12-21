#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

namespace cue
{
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

    /// @brief 変更がなければ Editor の履歴を増やさない
    [[nodiscard]] bool operator==(const AnimationPlayback &) const noexcept = default;
};

/// @brief 保存形式・実行・Play IPC のいずれでも同じ再生範囲を守る
[[nodiscard]] inline bool is_valid_animation_playback(const AnimationPlayback &a_value) noexcept
{
    return std::isfinite(a_value.startSeconds) && a_value.startSeconds >= 0.0f &&
           a_value.speed >= 0.0f && a_value.speed <= 16.0f &&
           std::isfinite(a_value.transitionSeconds) && a_value.transitionSeconds >= 0.0f &&
           (a_value.fromClip.has_value() || a_value.transitionSeconds == 0.0f);
}

/// @brief 移動速度で Idle・Walk・Run を選ぶ Object 固有の設定
struct AnimationLocomotion final
{
    std::array<std::uint16_t, 3> clips{0, 1, 2};
    float walkSpeed = 0.1f;
    float runSpeed = 3.0f;
    float blendSeconds = 0.2f;

    /// @brief 同値の編集を Undo 履歴に追加しない
    [[nodiscard]] bool operator==(const AnimationLocomotion &) const noexcept = default;
};

/// @brief 入力がちょうどしきい値と等しいときは速い方の状態へ移る
[[nodiscard]] inline bool is_valid_animation_locomotion(const AnimationLocomotion &a_value) noexcept
{
    return a_value.walkSpeed > 0.0f && a_value.runSpeed > a_value.walkSpeed &&
           std::isfinite(a_value.runSpeed) && std::isfinite(a_value.blendSeconds) && a_value.blendSeconds >= 0.0f;
}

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
};

/// @brief Frame 変換時の非有限値や、再生速度との乗算での Overflow を防ぐ
[[nodiscard]] inline bool is_valid_animation_frame(const AnimationPlaybackFrame &a_frame) noexcept
{
    return is_valid_animation_playback(a_frame.playback) &&
           a_frame.elapsedSeconds >= 0.0 && a_frame.elapsedSeconds <= 1.0e12 &&
           std::isfinite(a_frame.fromStartSeconds) && a_frame.fromStartSeconds >= 0.0 &&
           a_frame.fromSpeed >= 0.0f && a_frame.fromSpeed <= 16.0f;
}
} // namespace cue

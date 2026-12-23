#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/AssetIdentifiers.h>
#include <ECS/ECSManager.h>
#include <Foundation/Result.h>
#include <RenderData/AnimationPlayback.h>

namespace cue
{
struct TextureResource;

/// @brief Mesh ID と実行時の Base Color・Texture 上書きを所有する
/// Owner Thread で利用する。Project の ID 解決は描画側が行う
class MeshRendererComponent final : public ecs::IComponentTag
{
  public:
    /// @brief 組み込み Cube を参照する Component を作る
    MeshRendererComponent() = default;

    /// @brief Mesh 参照を所有する。Index を省くと Model 全体を選ぶ。失敗時は旧参照を保持する
    [[nodiscard]] Result<void> set_mesh_id(std::string_view a_assetId,
                                         std::optional<std::uint32_t> a_modelMeshIndex = {})
    {
        if (!is_valid_mesh_asset_id(a_assetId))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.asset"});
        }
        if (a_modelMeshIndex && is_builtin_mesh_id(a_assetId))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.model_mesh"});
        }
        try
        {
            std::string candidate(a_assetId);
            if (m_assetId != a_assetId)
            {
                m_animation.reset();
                m_locomotion.reset();
                m_markers.clear();
            }
            m_assetId = std::move(candidate);
            m_modelMeshIndex = a_modelMeshIndex;
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshRendererComponent.allocation"});
        }
    }

    /// @brief 所有 ID を Component の次の変更・移動・削除まで借用する
    [[nodiscard]] std::string_view mesh_id() const noexcept
    {
        return m_assetId;
    }

    /// @brief Model 内の Mesh 番号を所有値で返す
    [[nodiscard]] std::optional<std::uint32_t> model_mesh_index() const noexcept
    {
        return m_modelMeshIndex;
    }

    /// @brief Owner Thread で次のクリップを指定し、再生位置を更新する。無効な入力では旧設定を維持する
    [[nodiscard]] Result<void> set_animation(AnimationPlayback a_playback) noexcept
    {
        if (is_builtin_mesh_id(m_assetId) || !is_valid_animation_playback(a_playback))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.animation"});
        }
        m_animation = AnimationPlaybackFrame{a_playback};
        if (a_playback.rig)
        {
            m_animation->motion.extractedRoot = a_playback.rig->rootMotion;
        }
        m_includeInitialMarker = true;
        return Result<void>::success();
    }

    /// @brief World の生成時に移動速度 0 の状態を設定する
    [[nodiscard]] Result<void> configure_locomotion(
        AnimationLocomotion a_settings, std::shared_ptr<const AnimationLayers> a_layers = {},
        std::shared_ptr<const AnimationRig> a_rig = {}) noexcept
    {
        if (!is_valid_animation_locomotion(a_settings))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.locomotion"});
        }
        AnimationPlayback playback{a_settings.clips[0]};
        playback.layers = std::move(a_layers);
        playback.rig = std::move(a_rig);
        auto idle = set_animation(playback);
        if (idle.has_value())
        {
            m_locomotion = a_settings;
            m_locomotionState = 0;
            m_moveSpeed = 0.0f;
        }
        return idle;
    }

    /// @brief Owner Thread の Script から速度を渡し、次の Update で状態を選ぶ
    [[nodiscard]] Result<void> set_animation_speed(float a_speed) noexcept
    {
        if (!m_locomotion)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshRendererComponent.locomotion_missing"});
        }
        if (!std::isfinite(a_speed) || a_speed < 0.0f)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.move_speed"});
        }
        m_moveSpeed = a_speed;
        return Result<void>::success();
    }

    /// @brief Runtime で Clip を開始する。遷移元は次の Pose 評価までの現在の再生位置を保つ
    [[nodiscard]] Result<void> play_animation(std::uint16_t a_clip, float a_startSeconds, float a_speed,
                                              bool a_loops, float a_transitionSeconds,
                                              double a_sceneSeconds = 0.0) noexcept
    {
        const auto from = a_transitionSeconds > 0.0f
            ? std::optional{m_animation ? m_animation->playback.clip : std::uint16_t{0}} : std::nullopt;
        const AnimationPlayback playback{a_clip, a_startSeconds, a_speed, true, a_loops, from, a_transitionSeconds};
        if (is_builtin_mesh_id(m_assetId) || !is_valid_animation_playback(playback))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.animation"});
        }
        // Script が非ループ指定で開始した Clip に対応する Layer があれば、足の周期を維持して重ねる
        if (!a_loops && m_animation && m_animation->playback.layers)
        {
            const auto &layers = *m_animation->playback.layers;
            for (std::size_t index = layers.size(); index > 0; --index)
            {
                const auto &layer = layers[index - 1];
                if (!layer.isTriggered || layer.clip != a_clip)
                {
                    continue;
                }
                auto &motion = m_animation->motion;
                if (motion.actionLayer)
                {
                    const auto &active = layers[*motion.actionLayer];
                    if (!active.canInterrupt || active.priority > layer.priority)
                    {
                        return Result<void>::success();
                    }
                }
                motion.actionLayer = static_cast<std::uint16_t>(index - 1);
                motion.actionSeconds = static_cast<double>(layer.startSeconds) + a_startSeconds;
                m_actionSpeed = a_speed * layer.speed;
                m_includeActionMarker = true;
                return Result<void>::success();
            }
        }
        AnimationPlaybackFrame next{playback};
        if (m_animation)
        {
            next.motion = m_animation->motion;
            next.playback.rig = m_animation->playback.rig;
        }
        if (m_animation && m_animation->playback.layers)
        {
            next.playback.layers = m_animation->playback.layers;
            next.layerOffsetSeconds = m_animation->layerOffsetSeconds + m_animation->elapsedSeconds;
        }
        if (from)
        {
            next.hasRuntimeTransition = true;
            if (const auto &old = m_animation)
            {
                next.fromStartSeconds = old->playback.startSeconds + old->elapsedSeconds * old->playback.speed;
                next.fromSpeed = old->playback.isPlaying ? old->playback.speed : 0.0f;
                next.fromLoops = old->playback.isLooping;
                // 遷移途中に別の Clip が指定されたら、差し替える瞬間の合成姿勢を固定する
                const auto &previous = old->playback;
                if (previous.fromClip && old->elapsedSeconds < previous.transitionSeconds)
                {
                    try
                    {
                        auto frozen = std::make_shared<AnimationPoseSequence>();
                        if (old->interruptedPose)
                        {
                            *frozen = *old->interruptedPose;
                        }
                        else
                        {
                            const auto fromPosition = old->hasRuntimeTransition
                                ? old->fromStartSeconds + old->elapsedSeconds * old->fromSpeed : next.fromStartSeconds;
                            frozen->push_back({*previous.fromClip, fromPosition,
                                               old->hasRuntimeTransition ? old->fromLoops : previous.isLooping, 1.0f});
                        }
                        // 同じ Tick 内での連続変更では重みゼロのサンプルを記録しない
                        if (old->elapsedSeconds > 0.0)
                        {
                            if (frozen->size() == k_maxAnimationPoseSteps)
                            {
                                return Result<void>::failure(
                                    {ErrorCategory::InvalidState, "MeshRendererComponent.animation_interrupt_limit"});
                            }
                            frozen->push_back({previous.clip, next.fromStartSeconds, previous.isLooping,
                                               static_cast<float>(old->elapsedSeconds / previous.transitionSeconds)});
                        }
                        next.interruptedPose = std::move(frozen);
                    }
                    catch (const std::bad_alloc &)
                    {
                        return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshRendererComponent.interrupt"});
                    }
                }
            }
            else
            {
                next.fromStartSeconds = a_sceneSeconds;
                next.fromSpeed = 1.0f;
            }
        }
        if (!is_valid_animation_frame(next))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.animation_clock"});
        }
        m_animation = next;
        m_includeInitialMarker = true;
        return Result<void>::success();
    }

    /// @brief 一時停止・再開時は現在の位置と遷移を保持する
    [[nodiscard]] Result<void> set_animation_playing(bool a_playing) noexcept
    {
        if (!m_animation)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshRendererComponent.animation_missing"});
        }
        m_animation->playback.isPlaying = a_playing;
        return Result<void>::success();
    }

    /// @brief Clip 内の指定秒へ移動し、進行中の遷移を取り消す
    [[nodiscard]] Result<void> seek_animation(float a_seconds) noexcept
    {
        if (!m_animation)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshRendererComponent.animation_missing"});
        }
        auto value = m_animation->playback;
        value.startSeconds = a_seconds;
        value.fromClip.reset();
        value.transitionSeconds = 0.0f;
        auto sought = set_animation(value);
        if (sought.has_value())
        {
            m_includeInitialMarker = false;
        }
        return sought;
    }

    /// @brief Scene の設定を所有し、同時刻の定義順を変えずに時刻順へ並べる
    [[nodiscard]] Result<void> set_animation_markers(std::span<const AnimationMarker> a_markers)
    {
        if (!is_valid_animation_markers(a_markers) || is_builtin_mesh_id(m_assetId))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.markers"});
        }
        try
        {
            std::vector<AnimationMarker> markers(a_markers.begin(), a_markers.end());
            std::ranges::stable_sort(markers, {}, &AnimationMarker::seconds);
            m_markers = std::move(markers);
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshRendererComponent.markers"});
        }
    }

    /// @brief 通知設定を持つ Object に限って Clip 長を解決する
    [[nodiscard]] bool has_animation_markers() const noexcept
    {
        return !m_markers.empty();
    }

    /// @brief 通過したイベントを時刻順に列挙する。通常は前回を除外し、初回だけ開始位置を含める
    template <class Emit>
    [[nodiscard]] bool emit_animation_markers(const AnimationPlayback &a_clip, double a_before, double a_after,
                                              bool a_includeStart, double a_duration, Emit &&a_emit) const
    {
        if (!(a_duration > 0.0) || !std::isfinite(a_duration) || !std::isfinite(a_before) ||
            !std::isfinite(a_after) || a_before < 0.0 || a_after < a_before)
        {
            return false;
        }
        const double first = a_clip.isLooping ? std::floor(a_before / a_duration) : 0.0;
        const double last = a_clip.isLooping ? std::floor(a_after / a_duration) : 0.0;
        // 外部データに極端に短い Clip が含まれても Tick を占有しない
        constexpr double k_maxLoopsPerFrame = 1024.0;
        if (!std::isfinite(last) || last - first > k_maxLoopsPerFrame)
        {
            return false;
        }
        for (double offset = 0.0; offset <= last - first; ++offset)
        {
            for (const auto &marker : m_markers)
            {
                if (marker.clip != a_clip.clip || marker.seconds > a_duration)
                {
                    continue;
                }
                const auto time = (first + offset) * a_duration + marker.seconds;
                if ((time > a_before || (a_includeStart && time == a_before)) && time <= a_after &&
                    !a_emit(marker))
                {
                    return false;
                }
            }
        }
        return true;
    }

    /// @brief 物理側が確定した補正値を次の Snapshot まで所有する
    void set_animation_feet(std::shared_ptr<const AnimationFeet> a_feet) noexcept
    {
        if (m_animation)
        {
            m_animation->motion.feet = std::move(a_feet);
        }
    }

    /// @brief 移動と別に再生中の単発 Layer だけ、Model に再生時間を問い合わせる
    [[nodiscard]] std::optional<std::uint16_t> action_clip() const noexcept
    {
        if (!m_animation || !m_animation->motion.actionLayer)
        {
            return {};
        }
        return (*m_animation->playback.layers)[*m_animation->motion.actionLayer].clip;
    }

    /// @brief 移動制御に復帰する単発動作だけ、所有している Model の長さを問い合わせる
    [[nodiscard]] bool needs_animation_duration() const noexcept
    {
        return m_locomotion && m_animation && m_animation->playback.isPlaying && !m_animation->playback.isLooping;
    }

    /// @brief 単発の動作は完了まで保ち、完了時点の移動速度に応じたループへ復帰する
    void advance_animation(double a_seconds, std::optional<float> a_clipDuration = {}) noexcept
    {
        advance_animation(a_seconds, a_clipDuration, [](const AnimationPlayback &, double, double, bool) {});
    }

    /// @brief Play と製品共通で遷移先の経過区間だけを通知する。遷移元を二重に進めない
    template <class Visit>
    void advance_animation(double a_seconds, std::optional<float> a_clipDuration, Visit &&a_visit,
                           std::optional<float> a_actionDuration = {})
    {
        const auto advance = [this, &a_visit](double a_delta)
        {
            const auto &current = m_animation->playback;
            const auto before = current.startSeconds + m_animation->elapsedSeconds * current.speed;
            m_animation->elapsedSeconds += a_delta;
            const auto after = current.startSeconds + m_animation->elapsedSeconds * current.speed;
            if (after > before)
            {
                if (!m_markers.empty() || m_animation->motion.extractedRoot)
                {
                    a_visit(current, before, after, m_includeInitialMarker);
                }
                m_includeInitialMarker = false;
            }
        };
        if (m_animation && m_animation->playback.isPlaying)
        {
            if (const auto clip = action_clip())
            {
                auto &motion = m_animation->motion;
                const auto before = motion.actionSeconds;
                motion.actionSeconds += a_seconds * m_actionSpeed;
                if (!m_markers.empty() && motion.actionSeconds > before)
                {
                    const AnimationPlayback action{*clip, 0.0f, m_actionSpeed, true, false};
                    a_visit(action, before, motion.actionSeconds, m_includeActionMarker);
                    m_includeActionMarker = false;
                }
                if (a_actionDuration && motion.actionSeconds >= *a_actionDuration)
                {
                    // 終端のイベントを列挙した後に Layer を解放する
                    motion.actionLayer.reset();
                    motion.actionSeconds = 0.0;
                }
            }
            // 合成中は最後に入力された速度を保持し、次の遷移を合成完了まで待つ
            const auto &playback = m_animation->playback;
            if (m_locomotion && !playback.isLooping)
            {
                advance(a_seconds);
                const auto position = playback.startSeconds + m_animation->elapsedSeconds * playback.speed;
                if (!a_clipDuration || position < *a_clipDuration)
                {
                    return;
                }
                // 復帰した Clip が同一の場合も単発指定を解除する。余った時間だけループを進める
                a_seconds = playback.speed > 0.0f ? (std::min)(a_seconds, (position - *a_clipDuration) / playback.speed) : 0.0;
            }
            if (m_locomotion && (!playback.isLooping || m_animation->elapsedSeconds >= playback.transitionSeconds))
            {
                const std::size_t next = !m_locomotion->synchronizeStride && m_moveSpeed >= m_locomotion->runSpeed ? 2u :
                                         m_moveSpeed >= m_locomotion->walkSpeed ? 1u : 0u;
                if (!playback.isLooping || next != m_locomotionState)
                {
                    const auto clip = m_locomotion->clips[next];
                    // 同じ Clip を共有する状態の間では再生位置を維持する
                    if ((playback.isLooping && clip == playback.clip) ||
                        play_animation(clip, 0.0f, 1.0f, true, m_locomotion->blendSeconds).has_value())
                    {
                        m_locomotionState = next;
                    }
                }
            }
            if (m_locomotion && m_locomotion->synchronizeStride)
            {
                auto &motion = m_animation->motion;
                motion.walkClip = m_locomotion->clips[1];
                motion.runClip = m_locomotion->clips[2];
                if (m_locomotionState == 1)
                {
                    const auto target = std::clamp((m_moveSpeed - m_locomotion->walkSpeed) /
                        (m_locomotion->runSpeed - m_locomotion->walkSpeed), 0.0f, 1.0f);
                    const float delta = m_locomotion->blendSeconds > 0.0f
                        ? static_cast<float>(a_seconds / m_locomotion->blendSeconds) : 1.0f;
                    motion.runWeight += std::clamp(target - motion.runWeight, -delta, delta);
                }
                else if (m_animation->elapsedSeconds >= m_animation->playback.transitionSeconds)
                {
                    // 待機への遷移元には、最後の歩行・走行比を最後まで保持する
                    motion.runWeight = 0.0f;
                }
            }
            advance(a_seconds);
            if (m_animation->elapsedSeconds >= m_animation->playback.transitionSeconds)
            {
                m_animation->interruptedPose.reset();
            }
        }
    }

    /// @brief 描画用の確定した Object の時刻と設定を所有値で返す
    [[nodiscard]] std::optional<AnimationPlaybackFrame> animation() const noexcept
    {
        return m_animation;
    }

    /// @brief 描画に登録済みの Material を指定する。空なら Scene の Material 指定へ戻す
    /// 呼出側が ID の描画登録を確認する。検証・確保に失敗した場合は旧値を維持する
    [[nodiscard]] Result<void> set_material_override(std::string_view a_assetId)
    {
        if (!a_assetId.empty() && !is_valid_asset_id(a_assetId))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.material_id"});
        }
        try
        {
            std::string candidate(a_assetId);
            m_materialOverride = std::move(candidate);
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshRendererComponent.allocation"});
        }
    }

    /// @brief 現在の実行時 Material 指定を Component の次の変更・削除まで借用する
    [[nodiscard]] std::string_view material_override() const noexcept
    {
        return m_materialOverride;
    }

    /// @brief Asset 要求とは独立して Texture を保持する。空なら Material の設定に戻す
    void set_base_color_texture(std::shared_ptr<const TextureResource> a_texture) noexcept
    {
        m_texture = std::move(a_texture);
    }

    /// @brief 描画 Snapshot が Component の更新後も使える所有参照を返す
    [[nodiscard]] std::shared_ptr<const TextureResource> base_color_texture() const noexcept
    {
        return m_texture;
    }

    /// @brief 線形 RGBA を実行時の Base Color に設定する。空なら Material の色へ戻す
    /// Owner Thread で呼び、範囲外または非有限の入力では旧値を保つ
    [[nodiscard]] Result<void> set_base_color(std::optional<std::array<float, 4>> a_color)
    {
        if (a_color && !std::ranges::all_of(*a_color, [](float a_value) { return 0.0f <= a_value && a_value <= 1.0f; }))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.base_color"});
        }
        m_color = a_color;
        return Result<void>::success();
    }

    /// @brief 描画 Snapshot へ Base Color の所有値を返す
    [[nodiscard]] std::optional<std::array<float, 4>> base_color() const noexcept
    {
        return m_color;
    }

  private:
    std::string m_assetId{k_cubeMeshId};
    std::string m_materialOverride;
    std::shared_ptr<const TextureResource> m_texture;
    std::optional<std::array<float, 4>> m_color;
    std::optional<std::uint32_t> m_modelMeshIndex;
    std::optional<AnimationPlaybackFrame> m_animation;
    std::optional<AnimationLocomotion> m_locomotion;
    std::size_t m_locomotionState = 0;
    float m_moveSpeed = 0.0f;
    std::vector<AnimationMarker> m_markers;
    bool m_includeInitialMarker = true;
    float m_actionSpeed = 1.0f;
    bool m_includeActionMarker = true;
};
} // namespace cue

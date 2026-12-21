#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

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
        return Result<void>::success();
    }

    /// @brief World の生成時に移動速度 0 の状態を設定する
    [[nodiscard]] Result<void> configure_locomotion(AnimationLocomotion a_settings) noexcept
    {
        if (!is_valid_animation_locomotion(a_settings))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.locomotion"});
        }
        auto idle = set_animation(AnimationPlayback{a_settings.clips[0]});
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
        AnimationPlaybackFrame next{playback};
        if (from)
        {
            next.hasRuntimeTransition = true;
            if (const auto &old = m_animation)
            {
                next.fromStartSeconds = old->playback.startSeconds + old->elapsedSeconds * old->playback.speed;
                next.fromSpeed = old->playback.isPlaying ? old->playback.speed : 0.0f;
                next.fromLoops = old->playback.isLooping;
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
        return set_animation(value);
    }

    /// @brief 移動制御に復帰する単発動作だけ、所有している Model の長さを問い合わせる
    [[nodiscard]] bool needs_animation_duration() const noexcept
    {
        return m_locomotion && m_animation && m_animation->playback.isPlaying && !m_animation->playback.isLooping;
    }

    /// @brief 単発の動作は完了まで保ち、完了時点の移動速度に応じたループへ復帰する
    void advance_animation(double a_seconds, std::optional<float> a_clipDuration = {}) noexcept
    {
        if (m_animation && m_animation->playback.isPlaying)
        {
            // 合成中は最後に入力された速度を保持し、次の遷移を合成完了まで待つ
            const auto &playback = m_animation->playback;
            if (m_locomotion && !playback.isLooping)
            {
                m_animation->elapsedSeconds += a_seconds;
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
                const std::size_t next = m_moveSpeed >= m_locomotion->runSpeed ? 2u :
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
            m_animation->elapsedSeconds += a_seconds;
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
};
} // namespace cue

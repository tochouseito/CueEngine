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
#include <RenderData/MaterialProgram.h>
#include <Runtime/Components/AnimationControllerPlayer.h>
#include <Runtime/Components/MaterialComponent.h>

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
                m_liveSlots.clear();
                m_parameters.clear();
                m_locomotion.reset();
                m_controller.reset();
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

    /// @brief 定義だけを共有し、入力・遷移・姿勢はこの Object 用に初期化する。失敗時は元の再生を継続する
    [[nodiscard]] Result<void> configure_controller(
        std::shared_ptr<const AnimationController> a_controller, std::shared_ptr<const AnimationLayers> a_layers = {},
        std::shared_ptr<const AnimationRig> a_rig = {}) noexcept
    {
        if (!a_controller || !is_valid_animation_controller(*a_controller))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.controller"});
        }
        try
        {
            AnimationControllerPlayer player(std::move(a_controller));
            const auto &entry = player.state(player.index());
            AnimationPlayback playback{entry.clip, 0.0f, entry.speed, true, entry.isLooping};
            playback.layers = std::move(a_layers);
            playback.rig = std::move(a_rig);
            auto blend = player.blend(player.index(), {});
            auto started = set_animation(playback);
            if (started.has_value())
            {
                player.commit(nullptr);
                m_animation->motion.blend = std::move(blend);
                m_controller = std::move(player);
                m_locomotion.reset();
            }
            return started;
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshRendererComponent.controller_allocation"});
        }
    }

    /// @brief Script または Preview の入力を次の Update に反映する。不正な型・値では旧値を維持する
    [[nodiscard]] Result<void> set_animation_parameter(std::string_view a_name, AnimationParameterKind a_kind,
                                                       double a_value) noexcept
    {
        if (!m_controller)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "MeshRendererComponent.controller_missing"});
        }
        if (!m_controller->set_parameter(a_name, a_kind, a_value))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.parameter"});
        }
        return Result<void>::success();
    }

    /// @brief 遷移中は遷移先の状態番号を返す。未設定の場合は 0 を返す
    [[nodiscard]] std::uint16_t controller_state() const noexcept
    {
        return m_controller ? m_controller->index() : 0;
    }

    /// @brief Controller 未設定時または範囲外は値を返さない
    [[nodiscard]] std::optional<double> animation_parameter(std::size_t a_index) const noexcept
    {
        return m_controller ? m_controller->parameter(a_index) : std::nullopt;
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
            m_controller.reset();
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
                                              double a_sceneSeconds = 0.0, bool a_isControllerState = false) noexcept
    {
        const auto from = a_transitionSeconds > 0.0f
            ? std::optional{m_animation ? m_animation->playback.clip : std::uint16_t{0}} : std::nullopt;
        const AnimationPlayback playback{a_clip, a_startSeconds, a_speed, true, a_loops, from, a_transitionSeconds};
        if (is_builtin_mesh_id(m_assetId) || !is_valid_animation_playback(playback))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.animation"});
        }
        // Script が非ループ指定で開始した Clip に対応する Layer があれば、足の周期を維持して重ねる
        if (!a_isControllerState && !a_loops && m_animation && m_animation->playback.layers)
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
            next.motion.fromBlend = from ? m_animation->motion.blend : nullptr;
            next.motion.blend.reset();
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
                                               old->hasRuntimeTransition ? old->fromLoops : previous.isLooping, 1.0f,
                                               old->motion.fromBlend});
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
                                               static_cast<float>(old->elapsedSeconds / previous.transitionSeconds),
                                               old->motion.blend});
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
        // Script が直接ベース Clip を再生した場合は Controller の自動遷移を終える
        if (!a_isControllerState)
        {
            m_controller.reset();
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
        const auto blend = m_animation->motion.blend;
        auto sought = set_animation(value);
        if (sought.has_value())
        {
            m_animation->motion.blend = blend;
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

    /// @brief Exit Time と単発動作の復帰判定に必要な場合に限り Model の長さを問い合わせる
    [[nodiscard]] bool needs_animation_duration() const noexcept
    {
        return m_animation && m_animation->playback.isPlaying &&
               ((m_controller && m_controller->needs_duration()) || (m_locomotion && !m_animation->playback.isLooping));
    }

    /// @brief 単発の動作は完了まで保ち、完了時点の移動速度に応じたループへ復帰する
    Result<void> advance_animation(double a_seconds, std::optional<float> a_clipDuration = {}) noexcept
    {
        return advance_animation(a_seconds, a_clipDuration, [](const AnimationPlayback &, double, double, bool) {});
    }

    /// @brief Play と製品共通で遷移先の経過区間だけを通知する。遷移元を二重に進めない
    template <class Visit>
    Result<void> advance_animation(double a_seconds, std::optional<float> a_clipDuration, Visit &&a_visit,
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
            if (m_controller)
            {
                // 遷移前の時刻と入力で一度だけ評価し、姿勢の確保に失敗した場合は Trigger を残す
                const auto &source = m_animation->playback;
                const auto position = source.startSeconds + m_animation->elapsedSeconds * source.speed;
                const auto *edge = m_controller->select(position, a_clipDuration,
                                                        m_animation->elapsedSeconds < source.transitionSeconds);
                const auto next = edge ? edge->to : m_controller->index();
                try
                {
                    auto blend = m_controller->blend(next, m_animation->motion.blend);
                    if (edge)
                    {
                        const auto &node = m_controller->state(next);
                        auto changed = play_animation(node.clip, 0.0f, node.speed, node.isLooping, edge->seconds, 0.0, true);
                        if (!changed.has_value())
                        {
                            return changed;
                        }
                    }
                    m_animation->motion.blend = std::move(blend);
                    m_controller->commit(edge);
                }
                catch (const std::bad_alloc &)
                {
                    return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshRendererComponent.blend"});
                }
            }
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
                    return Result<void>::success();
                }
                // 復帰した Clip が同一の場合も単発指定を解除する。余った時間だけループを進める
                a_seconds = playback.speed > 0.0f ? (std::min)(a_seconds, (position - *a_clipDuration) / playback.speed) : 0.0;
            }
            if (m_locomotion && (!playback.isLooping || m_animation->elapsedSeconds >= playback.transitionSeconds))
            {
                const auto next = m_locomotion->select_state(m_locomotionState, m_moveSpeed);
                if (!playback.isLooping || next != m_locomotionState)
                {
                    // 位相同期時の Run は Walk のサンプル時刻を借り、姿勢の重みだけを変更する
                    const auto base = m_locomotion->synchronizeStride && next == 2 ? 1 : next;
                    const auto clip = m_locomotion->state(base).clip;
                    // 同じ Clip を共有する状態の間では再生位置を維持する
                    if ((playback.isLooping && clip == playback.clip) ||
                        play_animation(clip, 0.0f, 1.0f, true, m_locomotion->transition(next)).has_value())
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
                if (m_locomotionState == 1 || m_locomotionState == 2)
                {
                    const auto target = m_locomotion->run_weight(m_moveSpeed);
                    const auto seconds = m_locomotion->transition(m_locomotionState);
                    const float delta = seconds > 0.0f ? static_cast<float>(a_seconds / seconds) : 1.0f;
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
                m_animation->motion.fromBlend.reset();
            }
        }
        return Result<void>::success();
    }

    /// @brief Clip が同じ場合も現在の論理状態を Editor のプレビューへ返す
    [[nodiscard]] std::size_t locomotion_state() const noexcept
    {
        return m_locomotionState;
    }

    /// @brief 描画用の確定した Object の時刻と設定を所有値で返す
    [[nodiscard]] std::optional<AnimationPlaybackFrame> animation() const noexcept
    {
        auto frame = m_animation;
        if (frame && m_controller)
        {
            frame->controllerState = m_controller->index();
        }
        return frame;
    }

    /// @brief 描画に登録済みの Material を指定する。空なら Scene の Material 指定へ戻す
    /// 呼出側が ID の描画登録を確認する。検証・確保に失敗した場合は旧値を維持する
    [[nodiscard]] Result<void> set_material_override(std::string_view a_assetId)
    {
        if (!a_assetId.empty() && !is_valid_asset_id(a_assetId))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.material_id"});
        }
        if (m_materialOverride == a_assetId)
        {
            return Result<void>::success();
        }
        try
        {
            std::string candidate(a_assetId);
            m_materialOverride = std::move(candidate);
            if (std::ranges::none_of(m_liveSlots, [](const auto &a_slot) { return a_slot.slotId == "default"; }))
            {
                std::erase_if(m_parameters, [&](const auto &a_entry)
                              { return a_entry.slotId == "default" && a_entry.materialId != m_materialOverride; });
            }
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

    /// @brief 公開対象の Slot だけを変更する。解除すると元の Scene または Model の割り当てに戻る
    [[nodiscard]] Result<void> set_live_slot(std::string_view a_slot, std::string_view a_material)
    {
        if (!is_valid_model_material_slot_id(a_slot) || (!a_material.empty() && !is_valid_asset_id(a_material)))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.live_slot"});
        }
        auto found = std::ranges::find(m_liveSlots, a_slot, &MaterialSlotOverride::slotId);
        if (a_material.empty())
        {
            if (found != m_liveSlots.end())
            {
                m_liveSlots.erase(found);
                std::erase_if(m_parameters, [&](const auto &a_entry) { return a_entry.slotId == a_slot; });
            }
            return Result<void>::success();
        }
        try
        {
            if (found != m_liveSlots.end())
            {
                found->materialAssetId = a_material;
            }
            else if (m_liveSlots.size() < k_maxModelMaterialSlots)
            {
                m_liveSlots.push_back({std::string(a_slot), std::string(a_material)});
            }
            else
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "MeshRendererComponent.slot_limit"});
            }
            std::erase_if(m_parameters, [&](const auto &a_entry)
                          { return a_entry.slotId == a_slot && a_entry.materialId != a_material; });
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MeshRendererComponent.slot_allocation"});
        }
    }

    /// @brief Scene の保存値と分離した一時的な変更を Snapshot の作成中のみ借りる
    [[nodiscard]] std::span<const MaterialSlotOverride> live_slots() const noexcept
    {
        return m_liveSlots;
    }

    /// @brief 検証済みの定数を更新する。空なら保存値へ戻し、同じキーの更新では再確保しない
    [[nodiscard]] Result<void> set_material_parameter(std::string_view a_slot, std::string_view a_material,
                                                      std::string_view a_name, std::span<const float> a_values)
    {
        auto entry = std::ranges::find_if(m_parameters, [&](const auto &a_entry)
                                          { return a_entry.slotId == a_slot && a_entry.name == a_name; });
        if (a_values.empty())
        {
            if (entry != m_parameters.end())
            {
                m_parameters.erase(entry);
            }
            return Result<void>::success();
        }
        if (a_values.size() > 4 || !std::ranges::all_of(a_values, [](float a_value) { return std::isfinite(a_value); }))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MaterialParameter.value"});
        }
        std::array<float, 4> value{};
        if (a_values.size() == 1)
        {
            value.fill(a_values.front());
        }
        else
        {
            std::ranges::copy(a_values, value.begin());
        }
        const auto width = static_cast<std::uint32_t>(a_values.size());
        if (entry != m_parameters.end() && entry->materialId == a_material)
        {
            entry->value = value;
            entry->width = width;
            return Result<void>::success();
        }
        try
        {
            MaterialParameterValue next{std::string(a_slot), std::string(a_material), std::string(a_name), width,
                                        value};
            if (entry != m_parameters.end())
            {
                *entry = std::move(next);
            }
            else
            {
                m_parameters.push_back(std::move(next));
            }
            return Result<void>::success();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "MaterialParameter.allocation"});
        }
    }

    /// @brief 描画用 Snapshot に複製するまで現在の上書きを借用する
    [[nodiscard]] const std::vector<MaterialParameterValue> &material_parameters() const noexcept
    {
        return m_parameters;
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
    std::vector<MaterialSlotOverride> m_liveSlots;
    std::vector<MaterialParameterValue> m_parameters;
    std::shared_ptr<const TextureResource> m_texture;
    std::optional<std::array<float, 4>> m_color;
    std::optional<std::uint32_t> m_modelMeshIndex;
    std::optional<AnimationPlaybackFrame> m_animation;
    std::optional<AnimationControllerPlayer> m_controller;
    std::optional<AnimationLocomotion> m_locomotion;
    std::size_t m_locomotionState = 0;
    float m_moveSpeed = 0.0f;
    std::vector<AnimationMarker> m_markers;
    bool m_includeInitialMarker = true;
    float m_actionSpeed = 1.0f;
    bool m_includeActionMarker = true;
};
} // namespace cue

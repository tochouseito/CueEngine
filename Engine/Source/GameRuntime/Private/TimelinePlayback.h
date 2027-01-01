#pragma once

#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Result.h>
#include <Runtime/WorldHandle.h>

#include "GameTimelines.h"

namespace cue
{
class IAudioSystem;
class SceneStreaming;
class ScriptSystem;
class World;

/// @brief Session 内の演出が取得したものだけを追跡する。World と各サービスは Owner Thread で終了まで借りる
class TimelinePlayback final
{
  public:
    /// @brief Scene の切替をまたいで生存するサービスだけを保持する
    TimelinePlayback(World &a_world, ScriptSystem &a_scripts, SceneStreaming *a_scenes, IAudioSystem *a_audio);
    /// @brief Scene 公開後、最初の Script 更新より前に出現位置の設定と失効した対象の回収を行う
    [[nodiscard]] Result<void> prepare(SceneInstanceHandle a_startup, const GameTimelines *a_initial);
    /// @brief World 更新後に全 Scene の通知を固定し、通知先から再入した操作は次の Tick に残す
    [[nodiscard]] Result<void> dispatch(SceneInstanceHandle a_startup, GameTimelines *a_initial);
    /// @brief 所有中の Effect なら内部 SE も同じ停止元と診断位置に結び、対象外のときだけ false を返す
    [[nodiscard]] bool play_effect_audio(EntityHandle a_entity, std::string_view a_id, float a_gain);
    /// @brief World の終了前に自分の停止元だけへ通知する
    void shutdown();

  private:
    /// @brief 同一 Scene の別の出現からも参照されなくなった要求と枠だけを回収する
    void retire_unused_pools();

    struct Instance final
    {
        SceneInstanceHandle owner;
        std::string timelineId;
        std::string eventId;
        std::string location;
        EntityHandle target{};
        EntityHandle effect{};
        SceneInstanceHandle spawned{};
        std::uint64_t ticket{};
        std::uint64_t camera{};
        bool pooled = false;
        bool warnedAudio = false;
        std::stop_source audio{std::nostopstate};
    };
    struct Pool final
    {
        SceneInstanceHandle owner;
        std::string asset;
        std::uint32_t capacity;
        std::uint64_t ticket;
    };

    /// @brief 一つの境界だけを消費する。利用できない対象や素材は位置付きで報告して次の演出に進む
    [[nodiscard]] Result<void> apply(const TimelineCommand &a_command);
    /// @brief 初期化途中を含め、取得済みの実体を返却できる状態に保つ
    [[nodiscard]] Result<void> start(Instance &a_instance, const TimelineEvent &a_event, bool a_restore);
    /// @brief 同じ Scene の同じ設定だけでプールを共有し、通常生成には別の要求を発行する
    [[nodiscard]] Result<void> request_spawn(Instance &a_instance, const TimelineEvent &a_event);
    /// @brief I/O を待機せず公開済みの Prefab だけを配置する
    [[nodiscard]] Result<void> publish_spawn(Instance &a_instance);
    /// @brief 専用の Entity で Effect を再生し、対象にある既存の Effect を保存する
    [[nodiscard]] Result<void> start_effect(Instance &a_instance, const TimelineEvent &a_event);
    /// @brief 別の貸出や外部で再選択した Camera は取り消さない
    void release(Instance &a_instance);
    /// @brief Script 中の無効化でもその Tick の終了までに追従と発音を停止する
    [[nodiscard]] bool target_expired(const Instance &a_instance) const;

    World &m_world;
    ScriptSystem &m_scripts;
    SceneStreaming *m_scenes;
    IAudioSystem *m_audio;
    std::vector<TimelineCommand> m_batch;
    std::vector<Instance> m_instances;
    std::vector<Pool> m_pools;
};
} // namespace cue

#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <Assets/ResourceManager.h>
#include <Audio/AudioSystem.h>
#include <Foundation/CpuMemory.h>
#include <GameRuntime/GameSession.h>
#include <Jobs/JobSystem.h>
#include <Platform/Waiter.h>
#include <Platform/Windows/WindowsPlatform.h>
#include <Scene/SceneObjectKey.h>
#include <Script/ModuleEntry.h>

namespace
{
constexpr std::string_view k_startupId = "00111000-1111-4011-a111-000001111000";
constexpr std::string_view k_sceneId = "00222000-2222-4022-a222-000002222000";
constexpr std::string_view k_cubeId = "00222000-2222-4022-a222-000002222002";
constexpr std::string_view k_scriptId = "00222000-2222-4022-a222-000002222003";
constexpr std::string_view k_skyboxId = "00444000-4444-4044-a444-000004444000";
constexpr std::string_view k_loopId = "00555000-5555-4055-a555-000005555000";
constexpr std::string_view k_burstId = "00555000-5555-4055-a555-000005555001";
constexpr std::string_view k_prefabId = "00333000-3333-4033-a333-000003333000";
constexpr std::string_view k_poolId = "00333000-3333-4033-a333-000003333010";
constexpr std::string_view k_materialId = "00333000-3333-4033-a333-000003333012";

constexpr std::string_view k_pod = R"(prefabVersion=20
prefabId=00333000-3333-4033-a333-000003333010
name=Pod

[object 00333000-3333-4033-a333-000003333011]
name=Pod
mesh.assetId=cue://engine/mesh/cube
material.assetId=00333000-3333-4033-a333-000003333012
script.00333000-3333-4033-a333-000003333013.typeId=test.Pooled
script.00333000-3333-4033-a333-000003333013.schemaVersion=1
script.00333000-3333-4033-a333-000003333013.enabled=true
)";
constexpr std::string_view k_missingId = "00999000-9999-4099-a999-000009999000";
constexpr std::string_view k_missingScriptId = "00666000-6666-4066-a666-000006666000";

constexpr std::string_view k_timelineId = "33300000-2222-4022-a222-000002222000";
constexpr std::string_view k_scene = R"(formatVersion=28
sceneId=00222000-2222-4022-a222-000002222000
name=Streamed Room
ambientLight.color=0.5,1,0
ambientLight.intensity=0.75
skybox.textureAssetId=00444000-4444-4044-a444-000004444000
skybox.rotationRadians=1
skybox.intensity=2
skybox.diffuseIbl=true
skybox.diffuseIblIntensity=0.5
timeline=33300000-2222-4022-a222-000002222000|seconds|100||Intro

[object 00222000-2222-4022-a222-000002222001]
name=Camera
transform.position=0,0,3
transform.rotation=0,0,0,1
transform.scale=1,1,1
camera.projection=perspective
camera.fovYRadians=1.04719758
camera.near=0.1
camera.far=1000

[object 00222000-2222-4022-a222-000002222002]
name=Cube
mesh.assetId=cue://engine/mesh/cube
effect.playOnStart=false
script.00222000-2222-4022-a222-000002222003.typeId=test.Inspected
script.00222000-2222-4022-a222-000002222003.schemaVersion=1
script.00222000-2222-4022-a222-000002222003.enabled=true
)";

constexpr std::string_view k_prefab = R"(prefabVersion=13
prefabId=00333000-3333-4033-a333-000003333000
name=Streamed Prefab

[object 00333000-3333-4033-a333-000003333001]
name=Spawned
mesh.assetId=cue://engine/mesh/cube
effect.playOnStart=false
script.00333000-3333-4033-a333-000003333002.typeId=test.Spawned
script.00333000-3333-4033-a333-000003333002.schemaVersion=1
script.00333000-3333-4033-a333-000003333002.enabled=true
)";

constexpr std::string_view k_missingScript = R"(formatVersion=2
sceneId=00666000-6666-4066-a666-000006666000
name=Unknown Script

[object 00666000-6666-4066-a666-000006666001]
name=Missing
script.00666000-6666-4066-a666-000006666002.typeId=test.Missing
script.00666000-6666-4066-a666-000006666002.schemaVersion=1
script.00666000-6666-4066-a666-000006666002.enabled=true
)";

bool g_finished = false;
bool g_inspected = false;
bool g_prefabCompleted = false;
unsigned g_destroyedLoops = 0;
unsigned g_startedLoops = 0;
unsigned g_roomStarts = 0;
unsigned g_podStarts = 0;
bool g_survivorReused = false;
bool g_disposed = false;
std::weak_ptr<const cue::MaterialResource> g_sharedMaterial;

/// @brief 貸出された個体に付いた Script だけが世代ごとに開始する
class Pooled final : public cue::Behaviour
{
  public:
    /// @brief 待機中はカウントしない
    void start() override { ++g_podStarts; }
};

/// @brief 通常の SDK からの要求失敗を Test へ伝える
template <class T> T require(cue::Result<T> a_result)
{
    if (!a_result.has_value())
    {
        throw *a_result.try_error();
    }
    if constexpr (!std::same_as<T, void>)
    {
        return a_result.take_value();
    }
}

/// @brief Script の実行位置が失敗診断に残るようにする
void check(bool a_condition, const char *a_check)
{
    if (!a_condition)
    {
        throw cue::Error{cue::ErrorCategory::InvalidState, a_check};
    }
}

/// @brief 更新中に外部の Script と同じ入口から演出を操作する
enum class TestAction
{
    Start,
    PlayOnce,
    Disable,
    Enable,
    Wait,
    Seek,
    Stop,
    SwitchAndStop,
    Unload,
    CancelImmediately,
};

TestAction g_action = TestAction::Start;

class Director final : public cue::Behaviour
{
  public:
    /// @brief 元の Camera は演出の対象とは別に選択する
    void start() override
    {
        require(require(self()).set_main_camera());
    }

    /// @brief 読込の完了を待つ間は再生操作を繰り返さない
    void update() override
    {
        const auto object = require(self());
        const auto action = std::exchange(g_action, TestAction::Wait);
        switch (action)
        {
        case TestAction::Start:
            require(object.timeline(k_timelineId, CUE_TIMELINE_PLAY, 1, true));
            break;
        case TestAction::PlayOnce:
            require(object.timeline(k_timelineId, CUE_TIMELINE_PLAY, 1));
            break;
        case TestAction::Disable:
        case TestAction::Enable:
            require(require(find_by_name("Cut")).set_active(action == TestAction::Enable));
            break;
        case TestAction::Seek:
            require(object.timeline(k_timelineId, CUE_TIMELINE_SEEK, 1));
            break;
        case TestAction::CancelImmediately:
            require(object.timeline(k_timelineId, CUE_TIMELINE_PLAY, 1));
            require(object.timeline(k_timelineId, CUE_TIMELINE_STOP));
            break;
        case TestAction::SwitchAndStop:
            require(require(find_by_name("Cut")).set_main_camera());
            [[fallthrough]];
        case TestAction::Stop:
            require(object.timeline(k_timelineId, CUE_TIMELINE_STOP));
            break;
        case TestAction::Unload:
            require(object.unload_scene(require(object.scene_instance())));
            break;
        default:
            break;
        }
    }
};

/// @brief 同じ音源を複数の再生元が使っていても停止元が独立しているか調べる
class TimelineAudio final : public cue::IAudioSystem
{
  public:
    /// @brief 通常の Scene 音源はこの試験の対象外
    cue::Result<void> submit_scene(const cue::AudioScene &) override
    {
        return cue::Result<void>::success();
    }
    /// @brief 個別停止のない従来の入口に逃げないことを確認する
    cue::Result<void> play(std::string_view, cue::AudioBus, bool, float) override
    {
        throw cue::Error{cue::ErrorCategory::InvalidState, "Timeline.test.unowned"};
    }
    /// @brief Mixer の設定は変更しない
    cue::Result<void> set_volume(cue::AudioBus, float) override
    {
        return cue::Result<void>::success();
    }
    /// @brief 実機の出力先によらず、受付時の所有権を記録する
    cue::Result<void> play_owned(std::string_view a_id, cue::AudioBus a_bus, bool a_loop, float a_gain,
                                 std::stop_token a_owner, std::string_view a_location) override
    {
        check(a_id == k_burstId && a_owner.stop_possible(), "Timeline.test.audio_owner");
        if (a_location != "outside")
        {
            check(a_location.find("position=0s") != std::string_view::npos && (a_bus == cue::AudioBus::Bgm) == a_loop &&
                      a_gain == (a_loop ? 0.5f : 1.0f),
                  "Timeline.test.audio_settings");
        }
        voices.push_back(a_owner);
        return cue::Result<void>::success();
    }

    std::vector<std::stop_token> voices;
};

/// @brief 非同期に読み込まれた同じ Prefab を通常生成と 1 枠のプールの両方で検証する
void test_timeline(cue::ResourceManager &a_assets, std::unique_ptr<cue::RuntimeGameModule> a_module)
{
    using namespace std::chrono_literals;
    using namespace cue;
    SceneDescriptor descriptor;
    descriptor.formatVersion = 28;
    descriptor.sceneId = k_startupId;
    descriptor.name = "Timeline";
    SceneObjectDescriptor main;
    main.objectId = "00111000-1111-4011-a111-000001111001";
    main.name = "Main";
    main.camera.emplace();
    main.transform.emplace();
    main.scripts.push_back({"00111000-1111-4011-a111-000001111002", "test.Director"});
    SceneObjectDescriptor cut;
    cut.objectId = "00111000-1111-4011-a111-000001111003";
    cut.name = "Cut";
    cut.transform.emplace().position.x = 7;
    cut.camera.emplace();
    cut.effect = SceneEffectDescriptor{std::string(k_loopId), true};
    descriptor.objects = {main, cut};
    TimelineTrack track{"33300000-2222-4022-a222-000002222010", "Formation", cut.objectId};
    const auto add = [&](std::string a_suffix, TimelineEventKind a_kind, std::string_view a_asset) -> TimelineEvent &
    {
        return track.events.emplace_back(TimelineEvent{
            "33300000-2222-4022-a222-0000022220" + a_suffix, a_suffix, a_kind, 0, 2, {}, std::string(a_asset)});
    };
    auto &camera = add("11", TimelineEventKind::Camera, {});
    camera.blendSeconds = 0.1;
    camera.shakeAmplitude = 0.25f;
    auto &bgm = add("12", TimelineEventKind::Audio, k_burstId);
    bgm.isBgm = true;
    bgm.loopAudio = true;
    bgm.gain = 0.5f;
    add("13", TimelineEventKind::Audio, k_burstId);
    add("14", TimelineEventKind::Effect, k_loopId);
    add("15", TimelineEventKind::Effect, k_missingId);
    add("16", TimelineEventKind::SpawnPrefab, k_poolId);
    add("17", TimelineEventKind::SpawnPrefab, k_poolId).poolCapacity = 1;
    add("18", TimelineEventKind::SpawnPrefab, k_poolId).poolCapacity = 1;
    descriptor.timelines = {{std::string(k_timelineId), "Show", TimelineClock::Seconds, 2, {}, {track}}};

    auto scene = require(Scene::create(std::move(descriptor)));
    auto audio = std::make_unique<TimelineAudio>();
    const auto &voices = audio->voices;
    std::stop_source outside;
    require(audio->play_owned(k_burstId, AudioBus::Bgm, true, 1, outside.get_token(), "outside"));
    unsigned exhausted = 0;
    bool missing = false;
    bool expired = false;
    bool late = false;
    const auto report = [&](const ScriptDiagnostic &a_message)
    {
        const auto text = a_message.text;
        expired |= text.starts_with("Timeline.target.expired") && text.find(cut.objectId) != std::string_view::npos;
        late |= text.starts_with("Timeline.prefab.not_ready") && text.find(k_poolId) != std::string_view::npos;
        if (text.find("Timeline.pool.exhausted") != std::string_view::npos &&
            text.find("position=0s") != std::string_view::npos &&
            text.find("event=33300000-2222-4022-a222-000002222018") != std::string_view::npos)
        {
            ++exhausted;
        }
        if (text.find("Test.missing_fx") != std::string_view::npos &&
            text.find("position=0s") != std::string_view::npos && text.find(k_missingId) != std::string_view::npos)
        {
            missing = true;
        }
    };
    auto session =
        require(GameSession::create(scene, std::move(a_module), report, &a_assets, {}, {}, std::move(audio)));
    const auto tick = [&](TestAction a_action, std::chrono::milliseconds a_step = 0ms)
    {
        g_action = a_action;
        require(session->update(a_step));
        return require(session->snapshot());
    };
    const auto waitForSpawns = [&]
    {
        for (int attempt = 0; attempt < 1000; ++attempt)
        {
            auto frame = tick(TestAction::Wait);
            if (frame.objects.size() == 2)
            {
                check(frame.objects[0].world.values[3][0] == 7 && frame.objects[1].world.values[3][0] == 7,
                      "Timeline.test.formation");
                return;
            }
            std::this_thread::sleep_for(1ms);
        }
        check(false, "Timeline.test.spawn_timeout");
    };
    const auto first = tick(TestAction::Start);
    check(first.effectEmitters.size() == 2 && first.effectEmitters[0].origin.x == 7 &&
              first.effectEmitters[1].origin.x == 7,
          "Timeline.test.effect");
    // ブレンド開始時は切替前の位置にシェイクの初期振幅だけが加わる
    check(first.camera && first.camera->view.values[3][0] == -0.25f, "Timeline.test.shake");
    check(voices.size() == 3 && !voices[1].stop_requested() && !voices[2].stop_requested(), "Timeline.test.voices");
    waitForSpawns();
    check(missing && exhausted == 1, "Timeline.test.diagnostics");
    const auto blend = tick(TestAction::Wait, 50ms);
    check(blend.camera && blend.camera->view.values[3][0] < -2 && blend.camera->view.values[3][0] > -5,
          "Timeline.test.blend");
    const auto settled = tick(TestAction::Wait, 450ms);
    check(settled.camera && settled.camera->view.values[3][0] == -7, "Timeline.test.camera");
    // 先の貸出が返却処理中でも、周回の先頭で同じ枠を要求できる
    static_cast<void>(tick(TestAction::Wait, 1500ms));
    waitForSpawns();
    check(exhausted == 2 && voices.size() == 5 && voices[1].stop_requested() && voices[2].stop_requested(),
          "Timeline.test.loop");
    const auto sought = tick(TestAction::Seek);
    check(sought.camera && sought.camera->view.values[3][0] == -7 && sought.effectEmitters.size() == 1 &&
              sought.objects.empty() && voices.size() == 5 && voices[3].stop_requested() && voices[4].stop_requested(),
          "Timeline.test.seek");
    const auto stopped = tick(TestAction::Stop);
    check(stopped.camera && stopped.camera->view.values[3][0] == 0 && !voices.front().stop_requested(),
          "Timeline.test.stop");
    static_cast<void>(tick(TestAction::CancelImmediately));
    check(tick(TestAction::Wait).objects.empty() && voices.back().stop_requested(), "Timeline.test.pending_cancel");
    const auto before = g_podStarts;
    static_cast<void>(tick(TestAction::PlayOnce));
    const auto skipped = tick(TestAction::Wait, 2000ms);
    check(late && g_podStarts == before && skipped.objects.empty(), "Timeline.test.late_spawn");
    static_cast<void>(tick(TestAction::Start));
    waitForSpawns();
    const auto disabled = tick(TestAction::Disable);
    check(expired && disabled.objects.empty() && disabled.effectEmitters.empty() && voices.back().stop_requested() &&
              disabled.camera && disabled.camera->view.values[3][0] == 0,
          "Timeline.test.target_expired");
    static_cast<void>(tick(TestAction::Enable));
    static_cast<void>(tick(TestAction::Stop));
    static_cast<void>(tick(TestAction::Start));
    const auto external = tick(TestAction::SwitchAndStop);
    check(external.camera && external.camera->view.values[3][0] == -7, "Timeline.test.external_camera");
    static_cast<void>(tick(TestAction::Start));
    waitForSpawns();
    static_cast<void>(tick(TestAction::Unload));
    const auto end = tick(TestAction::Wait);
    check(end.objects.empty() && end.effectEmitters.empty() && voices.back().stop_requested() &&
              !voices.front().stop_requested() && !session->has_startup_scene(),
          "Timeline.test.unload");
    require(session->shutdown());
}

/// @brief Prefab の実体化後に通常の Script 初期化が実行されることを示す
class Spawned final : public cue::Behaviour
{
  public:
    /// @brief 新規 Instance 自身だけの Transform へ目印を付ける
    void start() override
    {
        transform.position.x += 3.0f;
        replace_effect(k_loopId);
        cancel_effect_change();
        replace_effect(k_loopId);
    }

    /// @brief 前の要求が失敗しても Loop を継続し、複数周期を過ぎた後に明示停止する
    void update() override
    {
        if (m_phase == 3 && update_tick() >= m_changedAt + 12)
        {
            stop_effect();
            stop_effect();
            replace_effect(k_burstId);
        }
    }

    /// @brief 取消・失敗・明示停止と自然終了が同じ通知にならないことを検査する
    void on_effect_event(cue::EffectEvent a_reason) override
    {
        using E = cue::EffectEvent;
        constexpr E expected[] = {E::Cancelled, E::Replaced, E::Failed, E::Stopped, E::Replaced, E::Completed};
        check(m_phase < std::size(expected) && a_reason == expected[m_phase], "Streaming.test.effect_order");
        ++m_phase;
        if (m_phase == 2)
        {
            m_changedAt = update_tick();
            replace_effect(k_missingId);
        }
        if (m_phase == 5)
        {
            m_changedAt = update_tick();
        }
        if (a_reason == E::Completed)
        {
            // 0.05 + 0.2 + 0.1 + 0.2 = 0.55 秒。16 ms で 35 Tick 目にだけ完了する
            check(update_tick() == m_changedAt + 34, "Streaming.test.effect_child_tail");
            g_prefabCompleted = true;
        }
    }

  private:
    unsigned m_phase = 0;
    std::uint64_t m_changedAt = 0;
};

/// @brief Inspector から設定した値を次の Tick に対象の位置だけへ反映する
class Inspected final : public cue::Behaviour
{
  public:
    /// @brief 同じ定義を使う追加 Scene ごとに再生を開始する
    void start() override
    {
        replace_effect(k_loopId);
        auto object = require(self());
        check(!object.prepare_pool(k_poolId, 2, 0, 1).has_value(), "Streaming.test.pool_settings");
        m_pool = require(object.prepare_pool(k_poolId, 1, 0, 1));
        m_room = ++g_roomStarts;
        check(require(object.timeline(k_timelineId, CUE_TIMELINE_INFO)).position == 0,
              "Streaming.test.timeline_fresh");
        require(object.timeline(k_timelineId, CUE_TIMELINE_PLAY, 1));
        // 読込完了までの最大待ち時間 (500 Tick × 16 ms) より広く実体ごとの確認区間を取る
        require(object.timeline(k_timelineId, CUE_TIMELINE_SEEK, m_room * 10.0));
    }

    /// @brief Loop の自然完了がなく、Scene 破棄時の通知だけが届く
    void on_effect_event(cue::EffectEvent a_reason) override
    {
        if (a_reason == cue::EffectEvent::SceneDestroyed)
        {
            ++g_destroyedLoops;
        }
        else
        {
            check(a_reason == cue::EffectEvent::Replaced, "Streaming.test.effect_loop");
            ++g_startedLoops;
        }
    }

    [[nodiscard]] cue::Result<void> set_property(std::string_view a_id,
                                                 const cue::ScriptPropertyValue &a_value) override
    {
        check(a_id == "height", "Streaming.test.property_id");
        m_height = static_cast<float>(a_value.number);
        return cue::Result<void>::success();
    }

    void update() override
    {
        transform.position.y = m_height;
        auto owner = require(self());
        const auto timing = require(owner.timeline(k_timelineId, CUE_TIMELINE_INFO));
        check(timing.isPlaying && timing.position >= m_room * 10.0 && timing.position < (m_room + 1) * 10.0,
              "Streaming.test.timeline_instance");
        // 完了を確認したチケットは以後の要求で期限切れになるため、再照会しない
        const auto state = m_pool.value ? require(owner.scene_load_status(m_pool)) : cue::ScriptAssetStatus::Cancelled;
        check(state != cue::ScriptAssetStatus::Failed, "Streaming.test.pool_load");
        if (m_room == 3 && state == cue::ScriptAssetStatus::Ready)
        {
            require(owner.cancel_scene_load(m_pool));
            check(require(owner.scene_load_status(m_pool)) == cue::ScriptAssetStatus::Cancelled,
                  "Streaming.test.pool_dispose");
        }
        else if (m_room == 3 && state == cue::ScriptAssetStatus::Cancelled)
        {
            m_pool = {};
            g_disposed = true;
        }
        else if (state == cue::ScriptAssetStatus::Ready)
        {
            // 同じ Scene の別 Instance がまだ所有している間は、既存の共有 Material を使い続ける
            check(!g_sharedMaterial.expired(), "Streaming.test.pool_shared");
            if (!m_pod.world)
            {
                m_pod = require(owner.acquire_pool(m_pool));
                check(m_pod.world && !require(owner.acquire_pool(m_pool)).world, "Streaming.test.pool_independent");
            }
            else if (g_destroyedLoops == 1 && !g_survivorReused)
            {
                if (require(owner.pool_info(m_pool)).inUse)
                {
                    check(require(owner.return_to_pool(m_pod)) && !require(owner.return_to_pool(m_pod)),
                          "Streaming.test.pool_return");
                }
                else
                {
                    const auto next = require(owner.acquire_pool(m_pool));
                    check(next.world && next.index == m_pod.index && next.generation != m_pod.generation,
                          "Streaming.test.pool_survivor");
                    m_pod = next;
                    g_survivorReused = true;
                }
            }
        }
        if (m_height < 0)
        {
            auto object = require(self());
            require(object.unload_scene(require(object.scene_instance())));
        }
    }

  private:
    float m_height = 0;
    unsigned m_room = 0;
    CueScriptSceneRequest m_pool{};
    CueScriptEntity m_pod{};
};

/// @brief 一つの Scene を複数回ロードし、Prefab と共有する Asset を段階的に返す
class StreamRooms final : public cue::Behaviour
{
  public:
    /// @brief 起動 Scene の初期化中にも要求を開始できることを確認する
    void start() override
    {
        auto object = require(self());
        // 上限に達した状態ではチケットも購読も作らず、予算復旧後の同じ要求を受け付ける
        const auto use = cue::CpuMemoryUse::Asset;
        const auto before = cue::cpu_memory_statistics(use);
        require(cue::set_cpu_memory_limit(use, before.allocatedBytes));
        const auto rejected = object.load_scene(k_sceneId);
        const auto after = cue::cpu_memory_statistics(use);
        require(cue::set_cpu_memory_limit(use, before.byteLimit));
        check(!rejected.has_value() && after.rejectionCount > before.rejectionCount &&
              after.allocatedBytes == before.allocatedBytes && !after.pendingBytes, "Streaming.test.budget");
        m_first = require(object.load_scene(k_sceneId));
        m_second = require(object.load_scene(k_sceneId));
        m_prefab = require(object.spawn_prefab(k_prefabId));
        m_missing = require(object.load_scene(k_missingId));
        m_missingScript = require(object.load_scene(k_missingScriptId));
        m_cancelled = require(object.load_scene(k_sceneId));
        require(object.cancel_scene_load(m_cancelled));
    }

    /// @brief 更新を続けながら要求を確認し、別々の寿命と Camera の明示選択を検証する
    void update() override
    {
        auto object = require(self());
        if (m_phase == 0)
        {
            check(require(object.scene_load_status(m_cancelled)) == cue::ScriptAssetStatus::Cancelled,
                  "Streaming.test.cancel");
            if (require(object.scene_load_status(m_first)) != cue::ScriptAssetStatus::Ready ||
                require(object.scene_load_status(m_second)) != cue::ScriptAssetStatus::Ready ||
                require(object.scene_load_status(m_prefab)) != cue::ScriptAssetStatus::Ready ||
                require(object.scene_load_status(m_missing)) != cue::ScriptAssetStatus::Failed ||
                require(object.scene_load_status(m_missingScript)) != cue::ScriptAssetStatus::Failed)
            {
                return;
            }
            if (!g_inspected || !g_prefabCompleted || g_startedLoops < 2 || g_podStarts < 2)
            {
                return;
            }
            const auto first = require(object.loaded_scene(m_first));
            const auto second = require(object.loaded_scene(m_second));
            const auto prefab = require(object.loaded_scene(m_prefab));
            check(first.index != second.index, "Streaming.test.scene_instances");
            check(require(object.find_by_name(first, "Cube")).handle().index !=
                  require(object.find_by_name(second, "Cube")).handle().index, "Streaming.test.scene_objects");
            const auto spawned = require(object.find_by_name(prefab, "Spawned"));
            check(require(spawned.transform()).position.x == 3.0f, "Streaming.test.prefab_start");
            check(require(object.main_camera()).world == 0, "Streaming.test.no_automatic_camera");
            require(require(object.find_by_name(second, "Camera")).set_main_camera());
            require(object.unload_scene(first));
            ++m_phase;
        }
        else if (m_phase == 1)
        {
            if (require(object.scene_load_status(m_first)) != cue::ScriptAssetStatus::Cancelled ||
                !g_survivorReused || g_podStarts < 3)
            {
                return;
            }
            const auto second = require(object.loaded_scene(m_second));
            check(require(object.main_camera()).world != 0, "Streaming.test.keep_other_camera");
            // 圧縮した完了履歴でも再取消ができる
            require(object.cancel_scene_load(m_first));
            check(!object.loaded_scene(m_first).has_value(), "Streaming.test.cancelled_instance");
            // 先に破棄した実体の枠を再利用させ、古い操作が新しい実体へ届かないことを確認する
            m_reloaded = require(object.load_scene(k_sceneId));
            require(object.unload_scene(second));
            // 1 Object の Prefab を手動 Unload せず、最後の Entity 破棄で要求枠ごと回収する
            const auto prefab = require(object.loaded_scene(m_prefab));
            require(require(object.find_by_name(prefab, "Spawned")).destroy());
            ++m_phase;
        }
        else if (m_phase == 2)
        {
            if (g_disposed && require(object.scene_load_status(m_reloaded)) == cue::ScriptAssetStatus::Ready && g_startedLoops == 3 &&
                require(object.scene_load_status(m_second)) == cue::ScriptAssetStatus::Cancelled &&
                require(object.scene_load_status(m_prefab)) == cue::ScriptAssetStatus::Cancelled)
            {
                check(require(object.main_camera()).world == 0, "Streaming.test.remove_main_camera");
                // 過去の取消確認を終えてから履歴の上限を超え、再読込した Scene は残す
                check_history(object);
                ++m_phase;
            }
        }
        else if (m_phase == 3)
        {
            check(require(object.scene_load_status(m_cancelled)) == cue::ScriptAssetStatus::Cancelled,
                  "Streaming.test.keep_latest_cancelled");
            require(object.unload_scene(require(object.scene_instance())));
            g_finished = true;
            ++m_phase;
        }
    }

  private:
    /// @brief 再読込済みの Scene を維持し、古い終了要求だけが受付成功時に失効することを確認する
    void check_history(const cue::GameObject &a_object)
    {
        std::vector<CueScriptSceneRequest> history;
        for (unsigned i = 0; i < 260; ++i)
        {
            m_cancelled = require(a_object.load_scene(k_sceneId));
            require(a_object.cancel_scene_load(m_cancelled));
            history.push_back(m_cancelled);
        }
        const auto oldest = std::ranges::find_if(history, [&](auto a_request)
        { return a_object.scene_load_status(a_request).has_value(); });
        check(oldest != history.end() && !a_object.load_scene("invalid").has_value() &&
              require(a_object.scene_load_status(*oldest)) == cue::ScriptAssetStatus::Cancelled,
              "Streaming.test.preserve_on_rejection");
        check(!a_object.scene_load_status(m_first).has_value() &&
              require(a_object.scene_load_status(m_reloaded)) == cue::ScriptAssetStatus::Ready,
              "Streaming.test.expire_only_finished");
    }

    CueScriptSceneRequest m_first{};
    CueScriptSceneRequest m_second{};
    CueScriptSceneRequest m_reloaded{};
    CueScriptSceneRequest m_prefab{};
    CueScriptSceneRequest m_missing{};
    CueScriptSceneRequest m_missingScript{};
    CueScriptSceneRequest m_cancelled{};
    int m_phase = 0;
};
} // namespace

CUE_DEFINE_SCRIPT_MODULE(cue::make_script_registration<StreamRooms>({"test.StreamRooms", "Stream Rooms", 1, {}}),
                         cue::make_script_registration<Director>({"test.Director", "Director", 1, {}}),
                         cue::make_script_registration<Inspected>({"test.Inspected", "Inspected", 1,
                             {{"height", "Height", cue::ScriptPropertyKind::Number, 0, false}}}),
                         cue::make_script_registration<Spawned>({"test.Spawned", "Spawned", 1, {}}),
                         cue::make_script_registration<Pooled>({"test.Pooled", "Pooled", 1, {}}))

/// @brief Scene と Prefab の実行経路を Worker から World・描画資源の公開境界まで確認する
int main()
{
    using namespace std::chrono_literals;
    try
    {
        auto factory = require(cue::create_windows_thread_factory());
        auto waiter = require(cue::create_windows_waiter());
        auto jobs = require(cue::JobSystem::create({.workerCount = 1}, *factory, *waiter));
        auto memory = require(cue::MemoryAllocator::create());
        std::atomic<unsigned> sceneReads = 0;
        std::atomic<bool> usedParserWorker = false;
        const auto owner = std::this_thread::get_id();
        cue::AsyncResourceLoaders loaders;
        loaders.readEffect = [](const cue::AssetId &a_id, std::stop_token)
        {
            cue::EffectAsset asset;
            asset.assetId = a_id.text();
            if (a_id.text() == k_loopId)
            {
                asset.emitters.front().playback = {0.0f, 0.0625f, 0, true};
            }
            else if (a_id.text() == k_burstId)
            {
                auto &nodes = asset.emitters;
                nodes.resize(2);
                nodes[0].node.id = 1;
                nodes[0].playback.startDelay = 0.05f;
                nodes[0].lifetime = 0.2f;
                nodes[1].node.id = 2;
                nodes[1].node.parentId = 1;
                nodes[1].playback.startDelay = 0.1f;
                nodes[1].lifetime = 0.2f;
                nodes[1].advanced.eventSource = 1;
                nodes[1].advanced.trigger = cue::EffectTrigger::Death;
            }
            else
            {
                return cue::Result<cue::EffectAsset>::failure({cue::ErrorCategory::InvalidArgument, "Test.missing_fx"});
            }
            return cue::Result<cue::EffectAsset>::success(std::move(asset));
        };
        loaders.readTexture = [](const cue::AssetId &a_id, std::stop_token)
        {
            check(a_id.text() == k_skyboxId, "Test.unexpected_texture");
            auto cube = std::make_shared<cue::TextureResource>();
            cube->assetId = a_id.text();
            cube->data.width = cube->data.height = 1;
            cube->data.isCube = true;
            cube->data.bytes.resize(6 * 4);
            return cue::Result<std::shared_ptr<const cue::TextureResource>>::success(std::move(cube));
        };
        std::atomic<unsigned> materialReads = 0;
        loaders.readMaterial = [&](const cue::AssetId &a_id, std::stop_token)
        {
            check(a_id.text() == k_materialId, "Test.unexpected_material");
            ++materialReads;
            cue::MaterialAsset material;
            material.assetId = a_id.text();
            return cue::Result<cue::MaterialAsset>::success(std::move(material));
        };
        loaders.readModel = [](const cue::AssetId &, std::stop_token)
        {
            return cue::Result<cue::ModelData>::failure({cue::ErrorCategory::InvalidArgument, "Test.unexpected_model"});
        };
        loaders.readScene = [&](const cue::AssetId &a_id, std::stop_token)
        {
            if (a_id.text() != k_sceneId && a_id.text() != k_missingScriptId)
            {
                return cue::Result<cue::MemoryBuffer>::failure({cue::ErrorCategory::InvalidArgument, "Test.missing"});
            }
            const bool isShared = a_id.text() == k_sceneId;
            if (isShared)
            {
                ++sceneReads;
            }
            const auto text = isShared ? k_scene : k_missingScript;
            auto data = require(memory->allocate(text.size()));
            std::ranges::copy(std::as_bytes(std::span(text.data(), text.size())), data.bytes().begin());
            return cue::Result<cue::MemoryBuffer>::success(std::move(data));
        };
        loaders.readPrefab = [](const cue::AssetId &a_id, std::stop_token)
        {
            if (a_id.text() == k_poolId)
            {
                const auto data = std::as_bytes(std::span(k_pod.data(), k_pod.size()));
                auto material = require(cue::AssetId::parse(k_materialId, cue::AssetKind::Material));
                return cue::Result<cue::PrefabResource>::success({a_id.text(), {data.begin(), data.end()}, {material}});
            }
            const auto bytes = std::as_bytes(std::span(k_prefab.data(), k_prefab.size()));
            return cue::Result<cue::PrefabResource>::success({a_id.text(), {bytes.begin(), bytes.end()}, {}});
        };
        auto assets = require(cue::ResourceManager::create_async(std::move(loaders), *factory));

        cue::SceneDescriptor startup;
        startup.formatVersion = 2;
        startup.sceneId = k_startupId;
        startup.name = "Streaming Test";
        startup.ambientLight.emplace().intensity = 0.25f;
        cue::SceneObjectDescriptor controller;
        controller.objectId = "00111000-1111-4011-a111-000001111001";
        controller.name = "Controller";
        controller.scripts.push_back({"00111000-1111-4011-a111-000001111002", "test.StreamRooms"});
        startup.objects.push_back(std::move(controller));
        auto scene = require(cue::Scene::create(std::move(startup)));
        auto module = require(cue::RuntimeGameModule::from_static(CueScriptGetModule));
        cue::SceneLoadingConfig config;
        config.jobs = jobs.get();
        config.parseScene = [&](const cue::SceneResource &a_source)
        {
            usedParserWorker = std::this_thread::get_id() != owner;
            std::vector<cue::AssetId> dependencies;
            if (a_source.assetId == k_sceneId)
            {
                dependencies.push_back(require(cue::AssetId::parse(k_skyboxId, cue::AssetKind::Texture)));
            }
            return cue::Scene::parse_packed(a_source.bytes(),
                require(cue::AssetId::parse(a_source.assetId, cue::AssetKind::Scene)), dependencies);
        };
        bool simulateBusy = true;
        std::vector<std::size_t> publishedCounts;
        std::vector<std::size_t> publishedMaterials;
        const auto recordPublication = [&](std::size_t a_models, std::size_t a_materials)
        {
            // Material だけが変化した公開を、同じ Model の再転送として数えない
            if (publishedCounts.empty() || publishedCounts.back() != a_models)
            {
                publishedCounts.push_back(a_models);
            }
            if (publishedMaterials.empty() || publishedMaterials.back() != a_materials)
            {
                publishedMaterials.push_back(a_materials);
            }
        };
        std::optional<std::size_t> pendingCount;
        std::size_t pendingMaterials = 0;
        unsigned pollCount = 0;
        config.prepareAssets.begin = [&](auto a_models, auto a_materials)
        {
            if (!a_materials.empty())
            {
                check(a_materials.size() == 1 && g_sharedMaterial.expired(), "Streaming.test.pool_dedup");
                g_sharedMaterial = a_materials.front();
            }
            check(!pendingCount, "Streaming.test.overlapping_preparation");
            pollCount = 0;
            pendingCount = a_models.size();
            pendingMaterials = a_materials.size();
            return cue::Result<void>::success();
        };
        config.prepareAssets.poll = [&]()
        {
            check(pendingCount.has_value(), "Streaming.test.poll_without_begin");
            return cue::Result<bool>::success(++pollCount >= 3);
        };
        config.prepareAssets.commit = [&]()
        {
            check(pendingCount.has_value() && pollCount == 3, "Streaming.test.commit_before_ready");
            recordPublication(*pendingCount, pendingMaterials);
            pendingCount.reset();
            return cue::Result<void>::success();
        };
        config.prepareAssets.cancel = [&]() { pendingCount.reset(); };
        config.publishAssets = [&](auto a_models, auto a_materials, bool a_isUnloading)
        {
            check(a_isUnloading, "Streaming.test.used_sync_publication_for_load");
            if (std::exchange(simulateBusy, false))
            {
                return cue::Result<void>::failure({cue::ErrorCategory::InvalidState, "SceneStreaming.render_busy"});
            }
            recordPublication(a_models.size(), a_materials.size());
            return cue::Result<void>::success();
        };
        // 起動定義を編集せず、同一 UUID を持つ追加 Scene だけに操作を送る
        config.hasPlayInspector = true;
        unsigned inspectorWarnings = 0;
        const auto report = [&](const cue::ScriptDiagnostic &a_diagnostic)
        {
            if (a_diagnostic.severity == 1 && a_diagnostic.text.starts_with("Play.inspector.startup_only"))
            {
                ++inspectorWarnings;
            }
        };
        auto session = require(cue::GameSession::create(scene, std::move(module), report, assets.get(), std::move(config)));
        std::string first;
        std::string second;
        bool verifiedSky = false;
        for (unsigned i = 0; i < 500 && !verifiedSky; ++i)
        {
            require(session->update(16ms));
            const auto loaded = session->loaded_scenes();
            if (pendingCount && !g_inspected)
            {
                check(require(session->snapshot()).objects.empty(), "Streaming.test.unready_scene_visible");
            }
            if (!g_inspected && loaded.size() == 2)
            {
                const auto view = require(session->snapshot(true));
                check(!session->active_streamed_skybox() && view.ambientLight && view.ambientLight->intensity == 0.25f,
                      "Streaming.test.startup_priority");
                if (first.empty())
                {
                    first = cue::make_scene_object_key(loaded.front().ticket, k_cubeId);
                    second = cue::make_scene_object_key(loaded.back().ticket, k_cubeId);
                    check(first != second && std::ranges::find(view.objectIds, first) != view.objectIds.end() &&
                          std::ranges::find(view.objectIds, second) != view.objectIds.end(), "Streaming.test.pick");
                    auto pose = require(session->read_transform(first));
                    pose.position.x = 3;
                    require(session->set_transform(first, pose));
                    require(session->set_property(first, k_scriptId, {"height", cue::ScriptPropertyKind::Number, 4}));
                }
                else
                {
                    const auto changed = require(session->read_transform(first));
                    const auto same = require(session->read_transform(second));
                    check(changed.position.x == 3 && changed.position.y == 4 &&
                          same.position.x == 0 && same.position.y == 0, "Streaming.test.isolation");
                    check(usedParserWorker && sceneReads == 1, "Streaming.test.background_shared_read");
                    g_inspected = true;
                }
            }
            if (g_finished && !session->has_startup_scene())
            {
                check(loaded.size() == 1, "Streaming.test.reload_count");
                const auto replacement = cue::make_scene_object_key(loaded.front().ticket, k_cubeId);
                const auto *sky = session->active_streamed_skybox();
                const auto view = require(session->snapshot(true));
                check(sky && sky->texture && sky->texture->assetId == k_skyboxId && sky->settings &&
                      sky->settings->isDiffuseIblEnabled && sky->settings->diffuseIblIntensity == 0.5f &&
                      view.ambientLight && view.ambientLight->intensity == 0.75f, "Streaming.test.new_environment");
                check(replacement != first && replacement != second && !session->set_transform(first, {}).has_value() &&
                      !session->set_property(first, k_scriptId, {"height", cue::ScriptPropertyKind::Number, 5}).has_value() &&
                      require(session->read_transform(replacement)).position.y == 0, "Streaming.test.stale");
                require(session->set_property(replacement, k_scriptId, {"height", cue::ScriptPropertyKind::Number, -1}));
                verifiedSky = true;
            }
            std::this_thread::sleep_for(1ms);
        }
        check(verifiedSky, "Streaming.test.timeout");
        check(g_podStarts == 3 && g_survivorReused && g_disposed && materialReads == 2 && g_sharedMaterial.expired(),
              "Streaming.test.pool_last_owner");
        for (unsigned i = 0; i < 8 && !session->loaded_scenes().empty(); ++i)
        {
            require(session->update(16ms));
        }
        check(!session->active_streamed_skybox() && !require(session->snapshot()).ambientLight &&
              scene.descriptor().objects.size() == 1, "Streaming.test.clear_environment");
        check(inspectorWarnings == 0 && g_prefabCompleted && g_destroyedLoops == 3, "Streaming.test.notifications");
        check(publishedCounts == std::vector<std::size_t>{1, 0, 1, 0} ||
              publishedCounts == std::vector<std::size_t>{1, 0}, "Streaming.test.shared_asset_lifetime");
        check(publishedMaterials == std::vector<std::size_t>{0, 1, 0, 1, 0}, "Streaming.test.pool_publication");
        check(require(session->snapshot()).objects.empty(), "Streaming.test.remove_objects");
        require(session->shutdown());
        test_timeline(*assets, require(cue::RuntimeGameModule::from_static(CueScriptGetModule)));
        require(jobs->shutdown());
        require(assets->shutdown());
        session.reset();
        assets.reset();
        const auto use = cue::CpuMemoryUse::Asset;
        cue::trim_cpu_memory(use);
        const auto retired = cue::cpu_memory_statistics(use);
        check(!retired.allocatedBytes && !retired.pendingBytes, "Streaming.test.budget_release");
        std::printf("Asset peak=%zu allocations=%zu rejected=%zu released=%zu remaining=%zu\n",
                    retired.peakAllocatedBytes, retired.allocationCount, retired.rejectionCount,
                    retired.releaseCount, retired.allocatedBytes);
        return 0;
    }
    catch (const cue::Error &a_error)
    {
        std::fprintf(stderr, "%s\n", a_error.operation.c_str());
        return 1;
    }
}

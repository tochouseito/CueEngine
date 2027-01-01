#include <ScriptPlay/PlayClient.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>

#include <Foundation/GameInput.h>
#include <Foundation/GamePointer.h>
#include <Math/Projection.h>
#include <Scene/Scene.h>
#include <Scene/SceneObjectKey.h>

#include "../Support/DebugConnection.h"
#include "../Support/RotateCubeCamera.h"
#include "CameraAimChecks.h"
#include "LiveMediaChecks.h"

namespace
{
constexpr const char *k_objectId = "9a00d731-7759-424c-9ade-fd086d624551";
constexpr const char *k_scriptId = "6c78eb99-aee8-4602-9fba-66fa96080f99";

/// @brief 非待機 Client の状態を期限まで進め、固まった場合も Test を終了する
bool wait_state(cue::PlayClient &a_client, cue::PlayState a_state, std::uint32_t a_timeout = 8000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(a_timeout);
    do
    {
        auto polled = a_client.poll();
        if (!polled.has_value())
            return false;
        if (a_client.state() == a_state)
            return true;
        if (a_client.state() == cue::PlayState::Failed && a_state != cue::PlayState::Failed)
        {
            std::fprintf(stderr, "Play failed: %.*s\n", static_cast<int>(a_client.error().size()),
                         a_client.error().data());
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

/// @brief File 書込をせず、未保存の Script 割当を持つ Scene を作る
cue::Result<cue::Scene> make_scene(std::string a_type = "sample.RotateCube", double a_mode = 0,
                                  unsigned int a_extraTransforms = 0)
{
    cue::SceneDescriptor descriptor;
    descriptor.sceneId = "8d94c2b1-9b6a-435c-ade7-c01f473c3951";
    descriptor.name = "Unsaved Play Snapshot";
    cue::SceneObjectDescriptor object;
    object.objectId = k_objectId;
    object.name = "Cube";
    object.transform = cue::math::floatTransform{};
    cue::ScriptDescriptor script;
    script.instanceId = k_scriptId;
    script.typeId = a_type;
    if (a_type == "test.Failure")
        script.properties.push_back({"mode", cue::ScriptPropertyKind::Number, a_mode, false});
    object.scripts.push_back(std::move(script));
    descriptor.objects.push_back(std::move(object));
    for (unsigned int i = 0; i < a_extraTransforms; ++i)
    {
        char id[37]{};
        std::snprintf(id, sizeof(id), "38a8ebd2-31db-42ec-8792-%012x", i);
        cue::SceneObjectDescriptor extra;
        extra.objectId = id;
        extra.name = id;
        extra.transform = cue::math::floatTransform{};
        descriptor.objects.push_back(std::move(extra));
    }
    if (a_type == "sample.RotateCube")
    {
        cue::tests::add_rotate_cube_camera(descriptor);
    }
    return cue::Scene::create(std::move(descriptor));
}

/// @brief Metadata 子 Process、未保存 Scene、型付き変更応答、停止・再実行を検証する
int test_play(const cue::Path &a_executable, const cue::Path &a_module)
{
    auto created = cue::PlayClient::create({a_executable, a_module, true, 0});
    if (!created.has_value())
        return __LINE__;
    auto client = created.take_value();
    auto described = client->describe();
    if (!described.has_value() || !wait_state(*client, cue::PlayState::Stopped) || client->types().size() != 1 ||
        client->types()[0].typeId != "sample.RotateCube")
        return __LINE__;
    const auto describeSession = client->session_id();
    auto scene = make_scene();
    if (!scene.has_value())
        return __LINE__;
    // Pipe の容量より大きい Snapshot を分割転送し、部分 Write / Read を検証する
    auto large = scene.try_value()->descriptor();
    for (unsigned index = 1; index <= 512; ++index)
    {
        char id[40]{};
        std::snprintf(id, sizeof(id), "a0000000-0000-4000-8000-%012x", index);
        cue::SceneObjectDescriptor object;
        object.objectId = id;
        object.name = std::string(200, 'A');
        large.objects.push_back(std::move(object));
    }
    scene = cue::Scene::create(std::move(large));
    if (!scene.has_value())
        return __LINE__;
    auto started = client->start(*scene.try_value());
    if (!started.has_value() || !wait_state(*client, cue::PlayState::Running) ||
        client->session_id() == describeSession)
        return __LINE__;
    const auto playSession = client->session_id();
    auto busy = client->start(*scene.try_value());
    if (busy.has_value() || client->state() != cue::PlayState::Running)
        return __LINE__;
    // float では上限と同じ値に丸められる入力を拒否し、同じ Session の次の変更は受け付ける
    const cue::ScriptPropertyValue outside{"speed", cue::ScriptPropertyKind::Number, std::nextafter(36000.0, 36001.0)};
    auto rejected = client->set_property(k_objectId, k_scriptId, outside);
    if (!rejected.has_value())
        return __LINE__;
    cue::ScriptPropertyValue value{"speed", cue::ScriptPropertyKind::Number, 36000, false};
    auto requested = client->set_property(k_objectId, k_scriptId, value);
    if (!requested.has_value())
        return __LINE__;
    bool hasRejection = false;
    bool hasAck = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!hasAck && std::chrono::steady_clock::now() < deadline)
    {
        auto polled = client->poll();
        if (!polled.has_value() || client->state() != cue::PlayState::Running)
            return __LINE__;
        for (const auto &ack : client->take_acknowledgements())
        {
            if (ack.objectId != k_objectId || ack.scriptInstanceId != k_scriptId)
                return __LINE__;
            if (ack.requestId == *rejected.try_value() && !hasRejection && !ack.isAccepted && ack.value == outside &&
                ack.error.find("speed") != std::string::npos)
            {
                hasRejection = true;
                continue;
            }
            if (!hasRejection || ack.requestId != *requested.try_value() || !ack.isAccepted || ack.value != value)
                return __LINE__;
            hasAck = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto stopped = client->stop();
    if (!hasAck || !stopped.has_value() || !wait_state(*client, cue::PlayState::Stopped))
        return __LINE__;
    // 同じ編集 Scene から新 Session を作り、前回の実行値や DLL Instance を再利用しない
    auto restarted = client->start(*scene.try_value());
    if (!restarted.has_value() || !wait_state(*client, cue::PlayState::Running) || client->session_id() == playSession)
        return __LINE__;
    stopped = client->stop();
    if (!stopped.has_value() || !wait_state(*client, cue::PlayState::Stopped))
        return __LINE__;
    // Ready より前の取消も正常な停止として扱い、次の Session を開始できる
    auto cancelledStart = client->start(*scene.try_value());
    if (!cancelledStart.has_value())
        return __LINE__;
    auto cancelledStop = client->stop();
    if (!cancelledStop.has_value() || !wait_state(*client, cue::PlayState::Stopped))
        return __LINE__;
    // 実 Window / SwapChain / SceneRenderer の経路も同じ Script Scene から完走させる
    auto visible = cue::PlayClient::create({a_executable, a_module, false, 10});
    if (!visible.has_value())
        return __LINE__;
    auto visibleScene = scene.try_value()->descriptor();
    visibleScene.objects[0].mesh = cue::SceneMeshDescriptor{};
    auto withCamera = cue::Scene::create(std::move(visibleScene));
    if (!withCamera.has_value())
        return __LINE__;
    const cue::DisplaySettings window{800, 450, 60, cue::DisplayMode::Windowed, 0, 0, 4, 3};
    auto visibleStarted = (*visible.try_value())->start(*withCamera.try_value(), window);
    // 起動の期限は子プロセス側で監視する。初回の描画と表示領域の再構築も含めて正常終了を待つ
    if (!visibleStarted.has_value() || !wait_state(**visible.try_value(), cue::PlayState::Stopped, 120000))
    {
        std::fprintf(stderr, "Visible Play state %d\n", static_cast<int>((*visible.try_value())->state()));
        return __LINE__;
    }
    return 0;
}

/// @brief 埋め込み Play の IPC を経由して Script へ入力を届け、Tick を越える保持と Reset を検証する
int test_embedded_input(const cue::Path &a_executable, const cue::Path &a_fixture)
{
    auto created = cue::PlayClient::create({a_executable, a_fixture, true, 0, true});
    auto scene = make_scene("test.Failure", 11);
    if (!created.has_value() || !scene.has_value())
    {
        return __LINE__;
    }
    // Local Transform と異なる所有値として、環境光・点光源・平行光を同じ View 応答で受け取る
    auto litScene = scene.try_value()->descriptor();
    litScene.ambientLight = cue::SceneAmbientLightDescriptor{{0.25f, 0.375f, 0.5f}, 0.125f};
    litScene.objects.front().pointLight = cue::ScenePointLightDescriptor{{1.0f, 0.5f, 0.25f}, 0.75f, 2.0f};
    litScene.objects.front().directionalLight = cue::SceneDirectionalLightDescriptor{{0.25f, 0.5f, 1.0f}, 0.5f, true};
    scene = cue::Scene::create(std::move(litScene));
    if (!scene.has_value())
    {
        return __LINE__;
    }
    auto client = created.take_value();
    const cue::DisplaySettings initial{1600, 900, 90, cue::DisplayMode::Windowed};
    const cue::DisplaySettings changed{1920, 1080, 120, cue::DisplayMode::Borderless, 0, 0, 4, 3};
    cue::HardwareSnapshot hardware;
    auto &tearing = hardware.features[static_cast<std::size_t>(cue::HardwareFeature::Tearing)];
    tearing = {false, false, true, false, cue::HardwareReason::Unsupported};
    if (!client->start(*scene.try_value(), initial, hardware).has_value() ||
        !wait_state(*client, cue::PlayState::Running))
    {
        return __LINE__;
    }
    const auto waitPose = [&](bool a_isReset)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        do
        {
            if (!client->poll().has_value() || client->state() != cue::PlayState::Running)
            {
                return false;
            }
            const auto *view = client->view_snapshot();
            if (view && view->transforms.size() == 1 && view->display == (a_isReset ? changed : initial))
            {
                const auto &render = view->render;
                if (!render.ambientLight || render.ambientLight->intensity != 0.125f ||
                    render.pointLights.size() != 1 || render.pointLights.front().range != 2.0f ||
                    render.directionalLights.size() != 1 ||
                    render.directionalLights.front().color != cue::math::float3{0.25f, 0.5f, 1.0f} ||
                    render.directionalLights.front().intensity != 0.5f ||
                    render.directionalLights.front().castsShadow != 1 ||
                    render.directionalLights.front().direction != cue::math::float3{0.0f, 0.0f, -1.0f})
                {
                    return false;
                }
                const auto &position = view->transforms.front().transform.position;
                // 親が渡した機器の状態を子の Script で照会し、次の Snapshot に反映された値を確認する
                if (position.x == 11.0f && position.y == 14.0f &&
                    view->transforms.front().transform.scale.x == (a_isReset ? 3.0f : 2.0f) &&
                    (a_isReset ? position.z == -1.0f : position.z >= 3.0f))
                {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };
    cue::GameInputState input;
    input.set_captured(true);
    input.set_key(cue::GameKey::A, true);
    input.set_key(cue::GameKey::D, true);
    input.set_button(cue::GameMouseButton::Left, true);
    input.add_motion(5, -3);
    input.add_wheel(-cue::k_inputWheelNotch, 2 * cue::k_inputWheelNotch);
    if (!client->submit_input(input.take_frame()).has_value())
    {
        return __LINE__;
    }
    input.set_key(cue::GameKey::A, false);
    input.set_button(cue::GameMouseButton::Left, false);
    if (!client->submit_input(input.take_frame()).has_value() || !waitPose(false))
    {
        return __LINE__;
    }
    input.set_captured(false);
    tearing.reason = cue::HardwareReason::Count;
    if (client->submit_hardware(hardware).has_value())
    {
        return __LINE__;
    }
    tearing = {true, true, true, true, cue::HardwareReason::None};
    if (!client->submit_hardware(hardware).has_value() || !client->submit_hardware(hardware).has_value() ||
        !client->submit_display(changed).has_value())
    {
        return __LINE__;
    }
    if (!client->submit_input(input.take_frame()).has_value() || !waitPose(true) ||
        !client->stop().has_value() || !wait_state(*client, cue::PlayState::Stopped))
    {
        return __LINE__;
    }
    return 0;
}

/// @brief Editor の描画待ちと、要求を受け取った子が応答しない場合を実際の Pipe で区別する
int test_view_timeout(const cue::Path &a_executable, const cue::Path &a_fixture)
{
    auto created = cue::PlayClient::create({a_executable, a_fixture, true, 0, true});
    // ID と Transform で 80 Byte ずつ入るため、1 回に受信できる 256 KiB を確実に超える。
    constexpr unsigned int k_extraTransforms = 3500;
    auto scene = make_scene("test.Failure", 0, k_extraTransforms);
    if (!created.has_value() || !scene.has_value())
    {
        return __LINE__;
    }
    auto client = created.take_value();
    if (!client->start(*scene.try_value()).has_value() || !wait_state(*client, cue::PlayState::Running))
    {
        return __LINE__;
    }

    // Running へ移った poll で最初の要求を予約する。次の送信まで従来の応答期限を超えて待つ。
    std::this_thread::sleep_for(std::chrono::seconds(16));
    if (!client->poll().has_value() || client->state() != cue::PlayState::Running)
    {
        return __LINE__;
    }
    // 送信後にも長い描画を挟み、分割応答の先頭だけで期限切れにならないことを確認する。
    std::this_thread::sleep_for(std::chrono::seconds(16));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!client->view_snapshot() && std::chrono::steady_clock::now() < deadline)
    {
        if (!client->poll().has_value() || client->state() != cue::PlayState::Running)
        {
            return __LINE__;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!client->view_snapshot() || client->view_snapshot()->transforms.size() != k_extraTransforms + 1 ||
        !client->stop().has_value() || !wait_state(*client, cue::PlayState::Stopped))
    {
        return __LINE__;
    }

    // 同じ Client を再起動し、更新中に停止する Script を確実に回収する。
    auto hung = make_scene("test.Failure", 5);
    if (!hung.has_value() || !client->start(*hung.try_value()).has_value() ||
        !wait_state(*client, cue::PlayState::Running) || !wait_state(*client, cue::PlayState::Failed, 25000) ||
        client->error() != "Play.view_timeout" || client->process_id() || client->view_snapshot())
    {
        return __LINE__;
    }
    return 0;
}

/// @brief 実行失敗と通知を分離し、大量通知時の停止と再起動時の履歴初期化も検証する
int test_play_logs(const cue::Path &a_executable, const cue::Path &a_fixture)
{
    auto created = cue::PlayClient::create({a_executable, a_fixture, true, 0, true});
    if (!created.has_value())
    {
        return __LINE__;
    }
    auto client = created.take_value();
    bool delayPoll = true;
    for (const int mode : {13, 14, 13})
    {
        auto scene = make_scene("test.Failure", mode);
        if (!scene.has_value() || !client->start(*scene.try_value()).has_value() ||
            !client->log_history().empty() || client->dropped_logs() || !wait_state(*client, cue::PlayState::Running))
        {
            return __LINE__;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (!client->poll().has_value() || client->state() != cue::PlayState::Running || !client->error().empty())
            {
                return __LINE__;
            }
            const auto *view = client->view_snapshot();
            if (view && view->tick >= 12 && client->log_history().size() >= (mode == 13 ? 2u : 128u))
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!client->view_snapshot() || client->view_snapshot()->tick < 12 || !client->stop().has_value() ||
            !client->stop_trace().requested || !client->stop_trace().sent)
        {
            return __LINE__;
        }
        if (delayPoll)
        {
            // 親の更新が停止期限をまたいでも、先に終了済みの子をタイムアウトと誤認しない
            std::this_thread::sleep_for(std::chrono::milliseconds(2200));
            delayPoll = false;
        }
        if (!wait_state(*client, cue::PlayState::Stopped) || client->process_id() ||
            !client->stop_trace().exited || !client->stop_trace().released || !client->stop_trace().pipeClosed)
        {
            return __LINE__;
        }
        const auto &logs = client->log_history();
        const auto source = std::string{" [test.Failure / "} + k_scriptId + "] ";
        if (mode == 13 && (logs.size() != 2 || client->dropped_logs() ||
                           logs.front() != "[Info]" + source + "開始 100%" || logs.back() != "[Error]" + source + "通知のみ"))
        {
            return __LINE__;
        }
        if (mode == 14 && (logs.size() != 128 || !client->dropped_logs() || logs.back() != "[Warning]" + source + "burst"))
        {
            return __LINE__;
        }
    }
    return 0;
}

/// @brief マウスとキーが静止したままでも Pad の変化だけで子の Script が更新されることを確認する
int test_embedded_gamepad(const cue::Path &a_executable, const cue::Path &a_fixture)
{
    auto created = cue::PlayClient::create({a_executable, a_fixture, true, 0, true});
    auto scene = make_scene("test.Failure", 12);
    if (!created.has_value() || !scene.has_value())
    {
        return __LINE__;
    }
    auto client = created.take_value();
    if (!client->start(*scene.try_value()).has_value() || !wait_state(*client, cue::PlayState::Running))
    {
        return __LINE__;
    }
    // Position は接続と両端の軸、Scale は保持と累積した押下・解放回数を 1 起点で表す
    const auto send = [&](const cue::GameInputFrame &a_frame, cue::math::float3 a_position, cue::math::float3 a_scale)
    {
        if (!client->submit_input(a_frame).has_value())
        {
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (!client->poll().has_value() || client->state() != cue::PlayState::Running)
            {
                return false;
            }
            if (const auto *view = client->view_snapshot(); view && view->transforms.size() == 1)
            {
                const auto &pose = view->transforms.front().transform;
                if (pose.position == a_position && pose.scale == a_scale)
                {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    cue::GameInputState input;
    input.set_captured(true);
    if (!send(input.take_frame(), {}, {1, 1, 1}))
    {
        return __LINE__;
    }
    input.set_gamepad(0, true, 0, {});
    if (!send(input.take_frame(), {1, 0, 0}, {1, 1, 1}))
    {
        return __LINE__;
    }
    input.set_gamepad(0, false, 0, {});
    if (!send(input.take_frame(), {}, {1, 1, 1}))
    {
        return __LINE__;
    }
    input.set_gamepad(0, true, 0, {});
    if (!send(input.take_frame(), {1, 0, 0}, {1, 1, 1}))
    {
        return __LINE__;
    }
    input.set_gamepad(0, true, 1, {});
    if (!send(input.take_frame(), {1, 0, 0}, {2, 2, 1}))
    {
        return __LINE__;
    }
    input.set_gamepad(0, true, 1, {0.75f});
    if (!send(input.take_frame(), {1, 0.75f, 0}, {2, 2, 1}))
    {
        return __LINE__;
    }
    input.set_gamepad(0, true, 0, {0.75f});
    if (!send(input.take_frame(), {1, 0.75f, 0}, {1, 2, 2}))
    {
        return __LINE__;
    }
    // 同一 Frame で押して離す操作を続けて行う。保持状態も前回のフラグも変わらない
    for (float count : {3.0f, 4.0f})
    {
        input.set_gamepad(0, true, 1, {0.75f});
        input.set_gamepad(0, true, 0, {0.75f});
        if (!send(input.take_frame(), {1, 0.75f, 0}, {1, count, count}))
        {
            return __LINE__;
        }
    }
    input.set_gamepad(cue::k_gamepadCount - 1, true, 0, {0, 0, 0, 0, 0, 0.5f});
    if (!send(input.take_frame(), {1, 0.75f, 0.5f}, {1, 4, 4}))
    {
        return __LINE__;
    }
    // 押下通知のない保持状態だけの変更も取り込む
    auto held = input.take_frame();
    held.gamepads.front().buttons.front() = cue::k_inputDown;
    if (!send(held, {1, 0.75f, 0.5f}, {2, 4, 4}) ||
        !send(input.take_frame(), {1, 0.75f, 0.5f}, {1, 4, 4}))
    {
        return __LINE__;
    }
    input.set_gamepad(0, false, 0, {});
    if (!send(input.take_frame(), {0, 0, 0.5f}, {1, 4, 4}))
    {
        return __LINE__;
    }
    input.set_gamepad(0, true, 1, {});
    if (!send(input.take_frame(), {1, 0, 0.5f}, {2, 5, 4}))
    {
        return __LINE__;
    }
    input.set_gamepad(0, false, 0, {});
    if (!send(input.take_frame(), {0, 0, 0.5f}, {1, 5, 5}))
    {
        return __LINE__;
    }
    input.set_captured(false);
    if (!send(input.take_frame(), {-1, 0, 0}, {1, 5, 5}))
    {
        return __LINE__;
    }
    input.set_captured(true);
    if (!send(input.take_frame(), {}, {1, 5, 5}) ||
        !client->stop().has_value() || !wait_state(*client, cue::PlayState::Stopped))
    {
        return __LINE__;
    }
    return 0;
}

/// @brief Editor と同じ埋め込み Play 経路で、Sample の移動と初期位置への復帰を確認する
int test_rotate_cube_input(const cue::Path &a_executable, const cue::Path &a_module)
{
    auto created = cue::PlayClient::create({a_executable, a_module, true, 0, true});
    auto scene = make_scene();
    if (!created.has_value() || !scene.has_value())
    {
        return __LINE__;
    }
    auto client = created.take_value();
    if (!client->start(*scene.try_value()).has_value() || !wait_state(*client, cue::PlayState::Running))
    {
        return __LINE__;
    }
    const auto wait_position = [&](const auto &a_match)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (!client->poll().has_value() || client->state() != cue::PlayState::Running)
            {
                return false;
            }
            // Camera も同じ Snapshot に入るため、並び順に依存せず Cube の位置だけを調べる
            if (const auto *view = client->view_snapshot())
            {
                for (const auto &object : view->transforms)
                {
                    if (object.objectId == k_objectId && a_match(object.transform.position))
                    {
                        return true;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    cue::GameInputState input;
    input.set_captured(true);
    input.set_key(cue::GameKey::W, true);
    input.set_key(cue::GameKey::D, true);
    if (!client->submit_input(input.take_frame()).has_value() ||
        !wait_position([](const auto &a_position) { return a_position.x > 0.1f && a_position.y > 0.1f; }))
    {
        return __LINE__;
    }
    input.set_key(cue::GameKey::W, false);
    input.set_key(cue::GameKey::D, false);
    // 押してすぐ離した場合も、次の更新で Space の押下を一度だけ扱う
    input.set_key(cue::GameKey::Space, true);
    input.set_key(cue::GameKey::Space, false);
    if (!client->submit_input(input.take_frame()).has_value() ||
        !wait_position([](const auto &a_position) { return a_position == cue::math::float3{}; }) ||
        !client->stop().has_value() || !wait_state(*client, cue::PlayState::Stopped))
    {
        return __LINE__;
    }
    return 0;
}

/// @brief Native 終了・通常失敗・無応答のすべてで呼出元 Process が継続できることを検証する
int test_failure(const cue::Path &a_executable, const cue::Path &a_fixture)
{
    for (int mode : {1, 3, 2})
    {
        auto created = cue::PlayClient::create({a_executable, a_fixture, true, 0});
        if (!created.has_value())
            return __LINE__;
        auto client = created.take_value();
        auto scene = make_scene("test.Failure", mode);
        if (!scene.has_value())
            return __LINE__;
        auto started = client->start(*scene.try_value());
        if (!started.has_value())
            return __LINE__;
        if (mode == 2)
        {
            // DLL 読込前に Stop が Start とまとめて届くと、無応答ではなく正常な起動キャンセルになる
            const auto loadedBy = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            while (client->types().empty())
            {
                if (!client->poll().has_value() || client->state() == cue::PlayState::Failed ||
                    std::chrono::steady_clock::now() >= loadedBy)
                {
                    return __LINE__;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            // start の中で固まる子にも停止要求は即座に返り、poll が期限で Job を終了する
            const auto initial = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - initial < std::chrono::milliseconds(100))
            {
                auto polled = client->poll();
                if (!polled.has_value())
                    return __LINE__;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            auto stop = client->stop();
            if (!stop.has_value() || !wait_state(*client, cue::PlayState::Failed, 4000) ||
                client->error() != "Play.stop_timeout")
            {
                std::fprintf(stderr, "Stop state %d, error: %.*s\n", static_cast<int>(client->state()),
                             static_cast<int>(client->error().size()), client->error().data());
                return __LINE__;
            }
        }
        else if (!wait_state(*client, cue::PlayState::Failed) || client->error().empty())
            return __LINE__;
    }
    return 0;
}

/// @brief 子が Code 0 で終了しても未知 Request / 不正 Header の応答を受理しない
int test_protocol(const cue::Path &a_executable)
{
    // 入力 Schema を提示しない旧世代の埋め込み子は、Play を続けても新しい Command を受け取らない
    auto legacyModule = a_executable.parent().join("legacy-input.dll");
    if (!legacyModule.has_value())
    {
        return __LINE__;
    }
    auto legacy = cue::PlayClient::create({a_executable, legacyModule.take_value(), true, 0, true});
    auto legacyScene = make_scene();
    if (!legacy.has_value() || !legacyScene.has_value())
    {
        return __LINE__;
    }
    auto &client = **legacy.try_value();
    cue::GameInputState input;
    input.set_captured(true);
    input.set_key(cue::GameKey::A, true);
    if (!client.start(*legacyScene.try_value()).has_value() || !wait_state(client, cue::PlayState::Running) ||
        !client.submit_input(input.take_frame()).has_value())
    {
        return __LINE__;
    }
    for (unsigned index = 0; index < 3; ++index)
    {
        if (!client.poll().has_value() || client.state() != cue::PlayState::Running)
        {
            return __LINE__;
        }
    }
    if (!client.stop().has_value() || !wait_state(client, cue::PlayState::Stopped))
    {
        return __LINE__;
    }

    // 不正な選択構成を子へ送る前に拒否し、既存の既定構成指定なしは維持する
    auto invalidModule = a_executable.parent().join("invalid-configuration.dll");
    if (!invalidModule.has_value())
        return __LINE__;
    for (const auto value : {0u, 4u})
    {
        auto invalid = cue::PlayClient::create(
            {a_executable, *invalidModule.try_value(), true, 0, false, static_cast<cue::ScriptConfiguration>(value)});
        if (invalid.has_value() || invalid.try_error()->operation != "Play.module_configuration")
            return __LINE__;
    }
    for (const auto *name : {"bad-ack.dll", "bad-header.dll", "bad-truncated.dll"})
    {
        auto module = a_executable.parent().join(name);
        if (!module.has_value())
            return __LINE__;
        auto created = cue::PlayClient::create({a_executable, module.take_value(), true, 0});
        if (!created.has_value())
            return __LINE__;
        auto scene = make_scene();
        if (!scene.has_value())
            return __LINE__;
        auto started = (*created.try_value())->start(*scene.try_value());
        if (!started.has_value() || !wait_state(**created.try_value(), cue::PlayState::Failed) ||
            (*created.try_value())->error().empty())
            return __LINE__;
    }
    // 複数 poll にまたがる大きな Metadata を、子の正常終了後も EOF まで回収する
    auto module = a_executable.parent().join("large-metadata.dll");
    if (!module.has_value())
        return __LINE__;
    auto created = cue::PlayClient::create({a_executable, module.take_value(), true, 0});
    if (!created.has_value())
        return __LINE__;
    auto described = (*created.try_value())->describe();
    if (!described.has_value() || !wait_state(**created.try_value(), cue::PlayState::Stopped) ||
        (*created.try_value())->types().size() != 256 || (*created.try_value())->types()[255].properties.size() != 32)
        return __LINE__;
    const auto &properties = (*created.try_value())->types().back().properties;
    if (properties[30].access.isPersistent || properties[31].access.isEditable || !properties[29].can_edit())
    {
        return __LINE__;
    }
    // Debug 子が許可前に Metadata を送り出した場合も、通常の応答として受理しない
    auto prematureModule = a_executable.parent().join("premature-debug-types.dll");
    if (!prematureModule.has_value())
        return __LINE__;
    auto premature = cue::PlayClient::create({a_executable, prematureModule.take_value(), true, 0});
    auto debugScene = make_scene();
    if (!premature.has_value() || !debugScene.has_value())
        return __LINE__;
    auto startedDebug = (*premature.try_value())->start_debug(*debugScene.try_value());
    if (!startedDebug.has_value() || !wait_state(**premature.try_value(), cue::PlayState::Failed) ||
        (*premature.try_value())->error() != "Play.message_protocol")
        return __LINE__;
    return 0;
}

/// @brief 存在しない DLL でも接続待機へ到達し、未接続の開始拒否と Stop / 再要求を確認する
int test_debug_wait(const cue::Path &a_executable)
{
    auto missing = a_executable.parent().join("must-not-load-before-debugger.dll");
    if (!missing.has_value())
        return __LINE__;
    auto created = cue::PlayClient::create({a_executable, missing.take_value(), true, 0});
    if (!created.has_value())
        return __LINE__;
    auto client = created.take_value();
    auto scene = make_scene();
    if (!scene.has_value())
        return __LINE__;
    for (unsigned run = 0; run < 2; ++run)
    {
        auto started = client->start_debug(*scene.try_value());
        if (!started.has_value() || !wait_state(*client, cue::PlayState::WaitingForDebugger) || !client->process_id() ||
            !client->is_debugging() || client->is_debugger_attached() || !client->types().empty())
            return __LINE__;
        auto continued = client->continue_debug();
        if (continued.has_value() || continued.try_error()->operation != "Play.debugger_not_attached" ||
            client->state() != cue::PlayState::WaitingForDebugger)
            return __LINE__;
        auto busy = client->start(*scene.try_value());
        if (busy.has_value() || client->state() != cue::PlayState::WaitingForDebugger)
            return __LINE__;
        bool rejectedThread = false;
        std::thread wrong(
            [&]()
            {
                auto continuedWrong = client->continue_debug();
                rejectedThread =
                    !continuedWrong.has_value() && !client->process_id() && !client->is_debugger_attached();
            });
        wrong.join();
        if (!rejectedThread)
            return __LINE__;
        auto stopped = client->stop();
        if (!stopped.has_value() || !wait_state(*client, cue::PlayState::Stopped) || client->process_id())
            return __LINE__;
    }
    return 0;
}
/// @brief 手作業のサンプルと同じ Scene 本文を使用し、Trigger の間隔や初期姿勢を重複定義しない
cue::Result<cue::Scene> load_sample_scene(const cue::Path &a_file)
{
    std::ifstream file(std::filesystem::u8path(a_file.utf8()), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return cue::Scene::parse(text);
}

/// @brief 追加 Scene と高速 Trigger を同じ起動・デバッガー接続・終了経路で検証する
int test_live_snapshot(const cue::Path &a_executable, const cue::Path &a_fixture, const cue::Path &a_root,
                       bool a_debug, std::string_view a_case)
{
    const bool trigger = a_case == "--trigger-crossing";
    const bool sample = a_case != "--multiscene";
    auto source = sample ? load_sample_scene(a_root) : make_scene("test.Failure", 51);
    const auto content = trigger ? a_root.parent() : sample ? a_root.parent().parent() : a_root;
    auto created = cue::PlayClient::create({a_executable, a_fixture, true, 0, true, {},
                                           content, a_case == "--game-ui" ? "0e138a08-8c72-4265-9045-5778dacc44e5" : ""});
    if (!source.has_value() || !created.has_value())
    {
        return __LINE__;
    }
    auto original = source.try_value()->serialize();
    auto client = created.take_value();
    cue::tests::DebugConnection debugger;
    bool attached = false;
    const auto wait = [&](const auto &a_predicate)
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(a_case == "--navigation-links" || a_case == "--camera-aim" ? 16 : 6);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if ((attached && !debugger.pump()) || !client->poll().has_value() ||
                client->state() == cue::PlayState::Failed)
            {
                break;
            }
            if (a_predicate())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::fprintf(stderr, "Play child: %.*s\n", int(client->error().size()), client->error().data());
        for (const auto &line : client->log_history())
        {
            std::fprintf(stderr, "%s\n", line.c_str());
        }
        return false;
    };
    if (a_debug)
    {
        if (!client->start_debug(*source.try_value()).has_value() ||
            !wait([&] { return client->state() == cue::PlayState::WaitingForDebugger; }) ||
            !debugger.attach(client->process_id()))
        {
            return __LINE__;
        }
        attached = true;
        if (!wait([&] { return client->is_debugger_attached(); }) || !client->continue_debug().has_value())
        {
            return __LINE__;
        }
    }
    else if (const auto launched = client->start(*source.try_value()); !launched.has_value())
    {
        std::fprintf(stderr, "Start: %s, child: %.*s\n", launched.try_error()->operation.c_str(),
                     int(client->error().size()), client->error().data());
        return __LINE__;
    }
    const auto finish = [&]
    {
        if (!client->stop().has_value() || !wait([&] { return client->state() == cue::PlayState::Stopped; }))
        {
            return __LINE__;
        }
        const auto after = source.try_value()->serialize();
        return original.has_value() && after.has_value() && *original.try_value() == *after.try_value() ? 0 : __LINE__;
    };
    if (a_case == "--prefab-pool")
    {
        // 右の個体は使い続け、左だけを返却して別の高さに配置し直す
        const auto completed = wait([&]
        {
            const auto *view = client->view_snapshot();
            if (!view || view->render.objects.size() != 2)
            {
                return false;
            }
            const auto placed = [&](float a_x, float a_y)
            {
                return std::ranges::any_of(view->render.objects, [&](const auto &a_mesh)
                {
                    const auto &position = a_mesh.world.values[3];
                    return position[0] == a_x && position[1] == a_y;
                });
            };
            const auto logs = client->log_history();
            const auto reported = [&](std::string_view a_message)
            {
                return std::ranges::any_of(logs, [&](const auto &a_log)
                { return a_log.find(a_message) != std::string::npos; });
            };
            return placed(-1, 1) && placed(1, 0) && reported("Pool exhausted") && reported("Pool expired") &&
                   reported("Pool reused");
        });
        return completed ? finish() : __LINE__;
    }
    if (a_case == "--camera-aim")
    {
        const auto result = cue::tests::check_camera_aim(*client, wait);
        return result == 0 ? finish() : result;
    }
    if (a_case == "--material-parameters")
    {
        // 実際の PlayHost から届いた値を確認し、入力後に強度だけが先に解除されることも調べる
        const auto matches = [&](std::size_t a_count, float a_minimum)
        {
            const auto *view = client->view_snapshot();
            if (!view || view->render.objects.size() != 2 || !view->render.camera)
            {
                return false;
            }
            const auto &objects = view->render.objects;
            const auto &values = objects[0].materialParameters;
            if (!objects[0].materialId || objects[0].materialId != objects[1].materialId ||
                !objects[1].materialParameters.empty() || values.size() != a_count)
            {
                return false;
            }
            return !a_count || (values[0].name == "SweepPosition" && values[0].value[0] >= a_minimum &&
                                values[0].width == 1 && values[0].materialId == *objects[0].materialId &&
                                values[1].name == "GlowColor" && values[1].width == 4 && values[1].value[2] == 1 &&
                                (a_count == 2 || (values[2].name == "GlowIntensity" && values[2].value[0] == 3)));
        };
        cue::GameInputState input;
        input.set_captured(true);
        if (!wait([&] { return matches(2, 0.05f); }) || !client->submit_input(input.take_frame()).has_value() ||
            !wait([&] { return matches(2, 0.2f); }))
        {
            return __LINE__;
        }
        input.set_key(cue::GameKey::Space, true);
        if (!client->submit_input(input.take_frame()).has_value() || !wait([&] { return matches(3, 0.2f); }) ||
            !wait([&] { return matches(2, 0.6f); }) || !wait([&] { return matches(0, 0); }))
        {
            return __LINE__;
        }
        return finish();
    }
    if (a_case == "--game-ui")
    {
        const auto matches = [&](std::string_view a_label, float a_power)
        {
            const auto *view = client->view_snapshot();
            if (!view || view->render.gameUi.size() != 5 || view->render.gameUiShapes.size() != 7)
            {
                return false;
            }
            const auto &widgets = view->render.gameUi;
            const auto &shapes = view->render.gameUiShapes;
            const auto &line = shapes[2];
            return line.kind == cue::GameUiShapeKind::Line && line.layer == 2 && line.thickness == 2 &&
                   shapes[3].textureAssetId == "7d1041ee-7bca-4229-a260-a7e0fa4c1eac" && shapes[3].slices[3] == 10 &&
                   shapes[4].points.size() == 4 && shapes[5].points == shapes[4].points && shapes[5].thickness == 2 &&
                   shapes[6].textureAssetId == shapes[3].textureAssetId && shapes[6].rotationDegrees == 30 &&
                   std::abs(shapes[6].geometry[0] - (0.70f + a_power * 0.17f)) < 0.001f &&
                   shapes[6].pivot[0] == 0.25f && shapes[6].color[3] == 0.85f && widgets[0].style &&
                   widgets[0].style->radius == 5 && widgets[0].style->background[3] == 0.8f &&
                   widgets[1].text == a_label && std::abs(widgets[3].fraction - a_power) < 0.001f &&
                   std::abs(widgets[4].fraction - a_power) < 0.001f;
        };
        if (!wait([&] { return matches("装備なし", 0.6f); }))
        {
            return __LINE__;
        }
        // Game View の画像以外を除外し、押した直後に外へ移動しても押下点が IPC で届くことを検査する
        cue::GameInputState input;
        // フォーカスを取得した Tick は入力のリセット。ホバーが届いた次の Tick から操作する
        const auto focus = [&]
        {
            input.set_captured(true);
            input.set_pointer(0.5f, 0.445f);
            return client->submit_input(input.take_frame()).has_value() && wait([&]
            {
                const auto *view = client->view_snapshot();
                return view && view->render.gameUi.size() == 5 && view->render.gameUi[2].isHovered;
            });
        };
        if (!focus())
        {
            return __LINE__;
        }
        bool equipped = false;
        float power = 0.6f;
        for (const auto &area : {std::array{0.0f, 0.0f, 1280.0f, 720.0f}, std::array{160.0f, 0.0f, 960.0f, 720.0f},
                                std::array{370.0f, 0.0f, 540.0f, 960.0f}})
        {
            const auto click = [&](unsigned a_index, float a_fraction)
            {
                const auto &rect = client->view_snapshot()->render.gameUi[a_index].rect;
                const auto point = cue::game_pointer(area[0] + area[2] * (rect[0] + rect[2] * a_fraction),
                                                     area[1] + area[3] * (rect[1] + 0.5f * rect[3]), area);
                if (!point || cue::game_pointer(area[0] - 1, area[1], area))
                {
                    return false;
                }
                input.set_pointer((*point)[0], (*point)[1]);
                input.set_button(cue::GameMouseButton::Left, true);
                input.set_pointer(0.02f, 0.01f);
                input.set_button(cue::GameMouseButton::Left, false);
                const auto frame = input.take_frame();
                return client->submit_input(frame).has_value();
            };
            equipped = !equipped;
            const auto *label = equipped ? "剣を装備中" : "装備なし";
            if (!click(2, 0.5f) || !wait([&] { return matches(label, power); }))
            {
                if (const auto *view = client->view_snapshot(); view && view->render.gameUi.size() == 5)
                {
                    std::fprintf(stderr, "Expected %s %.3f, got %s %.3f %.3f tick=%llu\n", label, power,
                                 view->render.gameUi[1].text.c_str(), view->render.gameUi[3].fraction,
                                 view->render.gameUi[4].fraction, static_cast<unsigned long long>(view->tick));
                }
                return __LINE__;
            }
            power = equipped ? 0.75f : 0.25f;
            if (!click(3, power) || !wait([&] { return matches(label, power); }))
            {
                return __LINE__;
            }
        }
        return finish();
    }
    if (a_case == "--scene-lifecycle")
    {
        // 表示変更と同じ入力座標系の Pointer を IPC から送り、C# が求めたレイを照合する
        cue::GameInputState input;
        input.set_captured(true);
        input.set_pointer(0.75f, 0.25f);
        const cue::DisplaySettings changed{1920, 1080, 60, cue::DisplayMode::Windowed, 0, 0, 4, 3};
        if (!wait([&] { return client->state() == cue::PlayState::Running; }) ||
            !client->submit_display(changed).has_value() || !client->submit_input(input.take_frame()).has_value())
        {
            return __LINE__;
        }
        // IPC は途中の Frame を省略できるため、固定 Tick の照準とは別に届いた描画値の対応を調べる
        bool sawStart = false;
        bool sawBlend = false;
        bool sawEnd = false;
        bool sawRailMarker = false;
        bool sawBlendMarker = false;
        bool mismatch = false;
        // 起動時の環境、Room の環境、カメラなしの状態を順に確認する
        if (!wait([&]
            {
                const auto *view = client->view_snapshot();
                if (!view || !view->hasStartupScene || !view->render.ambientLight ||
                    view->render.ambientLight->intensity != 0.25f || !view->render.camera ||
                    view->render.pointLights.size() != 1 || view->render.pointLights.front().range != 4.0f ||
                    // StartCube の Scale は 0.5。線は World 座標で届き、光源の範囲には Scale が掛からない
                    view->render.lines.size() != 1 || view->render.lines.front().start.y != -0.5f)
                {
                    return false;
                }
                // Script の通知に加えて、描画へ渡る Model と上書きした Slot の内容も確認する
                return std::ranges::any_of(view->render.objects, [](const auto &a_object)
                {
                    return a_object.meshId == "21f20640-188e-4212-ba01-43431bd4fa9e" &&
                           a_object.materialSlotOverrides.size() == 1 &&
                           a_object.materialSlotOverrides.front().materialAssetId == "2dfa128d-1459-4817-815c-ad0566bce595";
                });
            }) || !wait([&]
            {
                const auto *view = client->view_snapshot();
                // 起動 Scene が残っている間に追加の Room 側でカメラが切り替わる
                if (view && view->render.camera)
                {
                    const auto &camera = *view->render.camera;
                    const float t = (camera.verticalFovRadians - cue::math::degrees_to_radians(60.0f)) /
                                    cue::math::degrees_to_radians(30.0f);
                    sawStart |= std::abs(t) < 1e-5f;
                    if (t > 0.01f && t < 0.99f)
                    {
                        // 両端とも -Z 向き。ロール角にかかわらず View の Z 平行移動はカメラ位置の負値
                        sawBlend |= sawStart;
                        mismatch |= std::abs(camera.view.values[3][2] + std::lerp(2.325f, 4.0f, t)) > 1e-4f;
                    }
                    sawEnd |= sawBlend && std::abs(t - 1) < 1e-5f;
                    // Script が置いたマーカーの中心を、Play 経由で届いた描画行列から独立に求め直す
                    if (!view->render.gameUiShapes.empty())
                    {
                        const auto &marker = view->render.gameUiShapes.front();
                        const auto &rect = marker.geometry;
                        auto projection = cue::math::perspective_rh_zo(camera.verticalFovRadians, 4.0f / 3.0f,
                                                                       camera.nearClip, camera.farClip);
                        if (!projection.has_value() || marker.kind != cue::GameUiShapeKind::Outline)
                        {
                            mismatch = true;
                            return false;
                        }
                        const auto ndc = cue::math::transform_point(cue::math::float3{0.2f, 1.1f, 0.0f},
                                                                    camera.view * projection.take_value());
                        mismatch |= !ndc.has_value() ||
                                    std::abs(rect[0] + rect[2] * 0.5f - (1 + ndc.try_value()->x) * 0.5f) > 1e-5f ||
                                    std::abs(rect[1] + rect[3] * 0.5f - (1 - ndc.try_value()->y) * 0.5f) > 1e-5f;
                        sawRailMarker |= std::abs(t) < 1e-5f;
                        sawBlendMarker |= t > 0.01f && t < 0.99f;
                    }
                }
                return view && !view->hasStartupScene && view->loadedScenes.size() == 1 && view->render.camera &&
                       view->render.pointLights.empty() && view->render.lines.empty() &&
                       view->loadedScenes.front().definition->descriptor().skybox && view->render.ambientLight &&
                       view->render.ambientLight->intensity == 0.75f;
            }) || !wait([&]
            {
                const auto *view = client->view_snapshot();
                return view && !view->hasStartupScene && view->loadedScenes.empty() && !view->render.camera &&
                       !view->render.ambientLight && view->render.objects.empty();
            }) || !sawEnd || !sawRailMarker || !sawBlendMarker || mismatch)
        {
            return __LINE__;
        }
        // 描画 Snapshot と通知は別の IPC パケット。最終フレームの受信直後にも残りの通知を回収する
        if (!wait([&]
            {
                const auto history = client->log_history();
                return std::ranges::count_if(history, [](const auto &a_line)
                {
                    return a_line.find("M26 Effect SceneDestroyed") != std::string::npos;
                }) >= 3 && std::ranges::any_of(history, [](const auto &a_line)
                {
                    return a_line.find("M26 Visual cleared") != std::string::npos;
                });
            }))
        {
            return __LINE__;
        }
        const auto logs = client->log_history();
        // Prefab と、アンロードを挟む 2 回の Room で Script が経路の照合に成功したことを確認する
        const auto samples = [&](std::string_view a_sample)
        {
            return std::ranges::count_if(logs, [&](const auto &a_line)
                                         { return a_line.find(a_sample) != std::string::npos; });
        };
        if (samples("Camera World=(1,1,0) Depth=4 Ray=(1,1,-4) normalized") != 1 ||
            samples("Camera Pointer=(0.75,0.25) Aspect=4:3") != 1 ||
            samples("Spline Prefab L=4 P=(2.3,1.5,0) T=(1,0,0)") != 1 ||
            samples("Spline Room L=6 P=(0,0,1) T=(0,0,-1)") != 2 ||
            samples("Spline 0.5s Z=3 Gate=1") != 2 ||
            samples("Rail tick=15 ") != 2 || samples("Rail tick=45 ") != 2 ||
            samples("Blend tick=48 ") != 2 || samples("Blend tick=57 ") != 2 || samples("Blend tick=66 ") != 2 ||
            samples("Shake tick=34 ") != 2 || samples("Shake tick=49 ") != 2 || samples("Shake tick=53 ") != 2 ||
            samples("Spline 1.0s Z=1.5 Gate=1; 4.0s Z=1.5 Loops=2 Gate=2") != 2)
        {
            return __LINE__;
        }
        std::size_t count = 0;
        std::size_t visualCount = 0;
        constexpr std::array visualSequence{"M26 Visual cancelled", "M26 Visual model", "M26 Visual painted",
                                            "M26 Visual cleared"};
        constexpr std::array sequence{"M26 Effect Cancelled", "M26 Effect Replaced", "M26 Effect Completed",
                                      "M26 Effect SceneDestroyed"};
        for (const auto &line : logs)
        {
            if (line.find("Spline ") != std::string::npos || line.find("Camera ") != std::string::npos ||
                line.find("Rail ") != std::string::npos || line.find("Blend ") != std::string::npos ||
                line.find("Shake ") != std::string::npos)
            {
                std::printf("%s\n", line.c_str());
            }
            if (line.find("M26 Visual ") != std::string::npos)
            {
                if (visualCount == visualSequence.size() || line.find(visualSequence[visualCount]) == std::string::npos)
                {
                    return __LINE__;
                }
                ++visualCount;
            }
            if (line.find("M26 Effect ") != std::string::npos)
            {
                if (line.find(sequence[count % sequence.size()]) == std::string::npos)
                {
                    return __LINE__;
                }
                ++count;
            }
        }
        return count == sequence.size() * 3 && visualCount == visualSequence.size() ? finish() : __LINE__;
    }
    if (a_case == "--navigation-links")
    {
        const auto &objects = source.try_value()->descriptor().objects;
        const auto walker = std::ranges::find(objects, "Walker", &cue::SceneObjectDescriptor::name);
        if (walker == objects.end() || !wait([&]
        {
            const auto *view = client->view_snapshot();
            if (!view || view->loadedScenes.size() != 1 || view->loadedScenes.front().definition->descriptor().name != "Annex")
            {
                return false;
            }
            const auto pose = std::ranges::find(view->transforms, walker->objectId, &cue::PlayObjectTransform::objectId);
            if (pose == view->transforms.end() || pose->transform.position.x < 8.8f || pose->transform.position.y < 1.4f)
            {
                return false;
            }
            // Script からの経路指定は一度だけ。別 Scene の壁による遮断と解除を挟んで上段へ到着したこと
            constexpr std::array events{"NavigationLinks.requested", "NavigationLinks.blocked",
                                        "NavigationLinks.open", "NavigationLinks.arrived"};
            std::size_t next = 0;
            for (const auto &line : client->log_history())
            {
                if (line.find("NavigationLinks.") != std::string::npos)
                {
                    if (next == events.size() || !line.ends_with(events[next]))
                    {
                        return false;
                    }
                    ++next;
                }
            }
            return next == events.size();
        }))
        {
            return __LINE__;
        }
        return finish();
    }
    if (a_case == "--animation-controller")
    {
        return cue::tests::check_animation_controller(*client, wait) ? finish() : __LINE__;
    }
    if (a_case == "--locomotion")
    {
        return cue::tests::check_locomotion(*client, wait) ? finish() : __LINE__;
    }
    if (a_case == "--spatial-audio")
    {
        return cue::tests::check_spatial_audio(*client, wait) ? finish() : __LINE__;
    }
    if (trigger)
    {
        const auto &objects = source.try_value()->descriptor().objects;
        const auto player = std::ranges::find(objects, "Player", &cue::SceneObjectDescriptor::name);
        if (player == objects.end() || !wait([&]
            {
                const auto *view = client->view_snapshot();
                if (!view || view->tick < 4)
                {
                    return false;
                }
                const auto pose = std::ranges::find(view->transforms, player->objectId, &cue::PlayObjectTransform::objectId);
                // 1 Tick 内の Enter → Exit が二組なら Script が書き込んだ最終値は 4
                return pose != view->transforms.end() && pose->transform.position.y == 4.0f;
            }))
        {
            return __LINE__;
        }
        return finish();
    }
    // 同じ Object と Script の UUID が三組重なっても、追加した一組しか操作しない
    if (!wait([&]
        {
            const auto *view = client->view_snapshot();
            return view && view->hasStartupScene && view->loadedScenes.size() == 2 && view->transforms.size() == 3 &&
                   !view->render.ambientLight;
        }))
    {
        return __LINE__;
    }
    const auto first = cue::make_scene_object_key(client->view_snapshot()->loadedScenes.front().ticket, k_objectId);
    const auto second = cue::make_scene_object_key(client->view_snapshot()->loadedScenes.back().ticket, k_objectId);
    const auto setMode = [&](const auto &a_key, double a_mode)
    {
        return client->set_property(a_key, k_scriptId, {"mode", cue::ScriptPropertyKind::Number, a_mode});
    };
    cue::math::floatTransform pose;
    pose.position.x = 5;
    if (!client->set_transform(first, pose).has_value() || !setMode(first, 52).has_value() ||
        !wait([&]
        {
            const auto *view = client->view_snapshot();
            if (!view || view->transforms.size() != 3)
            {
                return false;
            }
            // Z は差し替え 1 回と自然終了 1 回を足した結果。別の Cube はどちらも初期姿勢を維持する
            return std::ranges::all_of(view->transforms, [&](const auto &a_entry)
            {
                return a_entry.transform.position == (a_entry.objectId == first ? cue::math::float3{5, 7, 3} :
                                                                                  cue::math::float3{});
            });
        }))
    {
        return __LINE__;
    }
    if (!setMode(k_objectId, 53).has_value() || !wait([&]
        {
            const auto *view = client->view_snapshot();
            return view && view->loadedScenes.size() == 2 &&
                cue::make_scene_object_key(view->loadedScenes.front().ticket, k_objectId) == second;
        }))
    {
        return __LINE__;
    }
    auto rejectedPose = client->set_transform(first, pose);
    auto rejectedMode = setMode(first, 52);
    bool poseAck = false;
    bool modeAck = false;
    if (!rejectedPose.has_value() || !rejectedMode.has_value() || !wait([&]
        {
            for (const auto &ack : client->take_transform_acknowledgements())
            {
                poseAck |= ack.requestId == *rejectedPose.try_value() && !ack.isAccepted;
            }
            for (const auto &ack : client->take_acknowledgements())
            {
                modeAck |= ack.requestId == *rejectedMode.try_value() && !ack.isAccepted;
            }
            return poseAck && modeAck;
        }))
    {
        return __LINE__;
    }
    if (!setMode(k_objectId, 54).has_value() || !wait([&]
        {
            const auto *view = client->view_snapshot();
            return view && !view->hasStartupScene && view->loadedScenes.size() == 2 &&
                   view->loadedScenes.front().definition->descriptor().skybox &&
                   view->loadedScenes.front().definition->descriptor().skybox->isDiffuseIblEnabled &&
                   view->loadedScenes.front().definition->descriptor().skybox->isSpecularIblEnabled &&
                   view->render.ambientLight && view->render.ambientLight->intensity == 0.75f &&
                   std::ranges::all_of(view->transforms, [](const auto &a_entry)
                   { return a_entry.transform.position == cue::math::float3{}; });
        }))
    {
        return __LINE__;
    }
    return finish();
}
} // namespace

/// @brief 同じ Build 構成の実行 File と DLL を受け取り、別 Process 契約を確認する
int main(int a_count, char **a_arguments)
{
    if (a_count == 5 &&
        (std::string_view(a_arguments[1]) == "--multiscene" ||
         std::string_view(a_arguments[1]) == "--camera-aim" ||
         std::string_view(a_arguments[1]) == "--prefab-pool" ||
         std::string_view(a_arguments[1]) == "--material-parameters" ||
         std::string_view(a_arguments[1]) == "--game-ui" || std::string_view(a_arguments[1]) == "--scene-lifecycle" ||
         std::string_view(a_arguments[1]) == "--navigation-links" ||
         std::string_view(a_arguments[1]) == "--locomotion" ||
         std::string_view(a_arguments[1]) == "--animation-controller" ||
         std::string_view(a_arguments[1]) == "--spatial-audio" ||
         std::string_view(a_arguments[1]) == "--trigger-crossing"))
    {
        auto executable = cue::Path::create(a_arguments[2]);
        auto fixture = cue::Path::create(a_arguments[3]);
        auto root = cue::Path::create(a_arguments[4]);
        if (!executable.has_value() || !fixture.has_value() || !root.has_value())
        {
            return 2;
        }
        for (bool debug : {false, true})
        {
            const auto result = test_live_snapshot(*executable.try_value(), *fixture.try_value(), *root.try_value(), debug,
                                                   a_arguments[1]);
            if (result)
            {
                std::fprintf(stderr, "%s debug=%d failed at line %d\n", a_arguments[1], debug, result);
                return 1;
            }
        }
        return 0;
    }
    if (a_count == 4 && (std::string_view{a_arguments[1]} == "--gamepad" ||
                         std::string_view{a_arguments[1]} == "--logs" ||
                         std::string_view{a_arguments[1]} == "--view-timeout"))
    {
        auto executable = cue::Path::create(a_arguments[2]);
        auto fixture = cue::Path::create(a_arguments[3]);
        if (!executable.has_value() || !fixture.has_value())
        {
            return 2;
        }
        const auto mode = std::string_view{a_arguments[1]};
        const auto test = mode == "--view-timeout" ? test_view_timeout
                        : mode == "--logs"         ? test_play_logs
                                                   : test_embedded_gamepad;
        const auto result = test(*executable.try_value(), *fixture.try_value());
        if (result)
        {
            std::fprintf(stderr, "%s Play test failed at line %d\n", a_arguments[1], result);
        }
        return result ? 1 : 0;
    }
    if (a_count != 5)
        return 2;
    auto executable = cue::Path::create(a_arguments[1]);
    auto module = cue::Path::create(a_arguments[2]);
    auto fixture = cue::Path::create(a_arguments[3]);
    auto protocol = cue::Path::create(a_arguments[4]);
    if (!executable.has_value() || !module.has_value() || !fixture.has_value() || !protocol.has_value())
        return 2;
    auto result = test_play(*executable.try_value(), *module.try_value());
    if (!result)
    {
        result = test_embedded_input(*executable.try_value(), *fixture.try_value());
    }
    if (!result)
    {
        result = test_rotate_cube_input(*executable.try_value(), *module.try_value());
    }
    if (!result)
        result = test_failure(*executable.try_value(), *fixture.try_value());
    if (!result)
        result = test_protocol(*protocol.try_value());
    if (!result)
        result = test_debug_wait(*executable.try_value());
    if (result)
        std::fprintf(stderr, "Script Play test failed at line %d\n", result);
    return result ? 1 : 0;
}

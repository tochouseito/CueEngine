#include <ScriptPlay/PlayClient.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>

#include <Foundation/GameInput.h>
#include <Scene/Scene.h>

#include "../Support/RotateCubeCamera.h"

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
    cue::ScriptPropertyValue value{"speed", cue::ScriptPropertyKind::Number, 180, false};
    auto requested = client->set_property(k_objectId, k_scriptId, value);
    if (!requested.has_value())
        return __LINE__;
    bool hasAck = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!hasAck && std::chrono::steady_clock::now() < deadline)
    {
        auto polled = client->poll();
        if (!polled.has_value() || client->state() != cue::PlayState::Running)
            return __LINE__;
        for (const auto &ack : client->take_acknowledgements())
        {
            if (ack.requestId != *requested.try_value() || !ack.isAccepted || ack.objectId != k_objectId ||
                ack.scriptInstanceId != k_scriptId || ack.value != value)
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
            !wait_state(*client, cue::PlayState::Stopped) || client->process_id())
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
} // namespace

/// @brief 同じ Build 構成の実行 File と DLL を受け取り、別 Process 契約を確認する
int main(int a_count, char **a_arguments)
{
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

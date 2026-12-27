#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>

#include <Windows.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <Foundation/GameInput.h>
#include <ScriptPlay/PlayClient.h>

namespace cue::tests
{
/// @brief この試験の子プロセスのピーク値だけを取得する。システムの録音、音量変更は行わない
class PlayMeter final
{
  public:
    PlayMeter() : m_com(CoInitializeEx(nullptr, COINIT_MULTITHREADED))
    {
    }
    ~PlayMeter()
    {
        m_meter.Reset();
        if (SUCCEEDED(m_com))
        {
            CoUninitialize();
        }
    }
    PlayMeter(const PlayMeter &) = delete;
    PlayMeter &operator=(const PlayMeter &) = delete;

    /// @brief 共有セッションや別プロセスの音は検証値に使わない
    bool connect(DWORD a_process)
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IMMDeviceEnumerator> devices;
        ComPtr<IMMDeviceCollection> outputs;
        UINT count = 0;
        if (FAILED(m_com) || FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                                    IID_PPV_ARGS(devices.GetAddressOf()))) ||
            FAILED(devices->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, outputs.GetAddressOf())) ||
            FAILED(outputs->GetCount(&count)))
        {
            std::fprintf(stderr, "Meter: failed to enumerate outputs, COM status %ld\n", m_com);
            return false;
        }
        for (UINT i = 0; i < count; ++i)
        {
            ComPtr<IMMDevice> device;
            if (SUCCEEDED(outputs->Item(i, device.GetAddressOf())) && connect_device(*device.Get(), a_process))
            {
                return true;
            }
        }
        return false;
    }

    /// @brief XAudio2 の出力機器を列挙し、出力先がシステムの既定と異なる場合も追跡する
    bool connect_device(IMMDevice &a_device, DWORD a_process)
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IAudioSessionManager2> manager;
        ComPtr<IAudioSessionEnumerator> active;
        int count = 0;
        if (FAILED(a_device.Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr,
                                    reinterpret_cast<void **>(manager.GetAddressOf()))) ||
            FAILED(manager->GetSessionEnumerator(active.GetAddressOf())) || FAILED(active->GetCount(&count)))
        {
            std::fprintf(stderr, "Failed to enumerate sessions\n");
            return false;
        }
        for (int i = 0; i < count; ++i)
        {
            ComPtr<IAudioSessionControl> session;
            ComPtr<IAudioSessionControl2> control;
            DWORD pid = 0;
            if (SUCCEEDED(active->GetSession(i, session.GetAddressOf())) && SUCCEEDED(session.As(&control)) &&
                control->GetProcessId(&pid) == S_OK && pid == a_process)
            {
                const auto status = session.As(&m_meter);
                const auto channels = SUCCEEDED(status) ? m_meter->GetMeteringChannelCount(&m_channels) : status;
                std::printf("Session meter status %ld, channels %u\n", channels, m_channels);
                return SUCCEEDED(channels) && m_channels >= 2 && m_channels <= m_values.size();
            }
        }
        return false;
    }

    /// @brief 左右チャンネルの最大値を更新し短い衝撃音の取りこぼしを減らす
    bool read(std::array<float, 2> &a_levels)
    {
        if (!m_meter || FAILED(m_meter->GetChannelsPeakValues(m_channels, m_values.data())))
        {
            return false;
        }
        for (std::size_t i = 0; i < a_levels.size(); ++i)
        {
            a_levels[i] = (std::max)(a_levels[i], m_values[i]);
        }
        return true;
    }

  private:
    HRESULT m_com;
    Microsoft::WRL::ComPtr<IAudioMeterInformation> m_meter;
    UINT m_channels = 0;
    std::array<float, 64> m_values{};
};

/// @brief 上段だけを駆動し、入力のない下段と比較する。遷移元にも方向変更時の合成比が残ることを確認する
template<class Wait> bool check_animation_controller(PlayClient &a_client, const Wait &a_wait)
{
    bool idle = false;
    bool walking = false;
    bool running = false;
    bool turning = false;
    bool gesture = false;
    bool returned = false;
    bool independent = true;
    const bool success = a_wait([&]
    {
        const auto *view = a_client.view_snapshot();
        if (!view || view->render.objects.size() != 2 || !view->render.objects.front().animation ||
            !view->render.objects.back().animation)
        {
            return false;
        }
        const auto &actor = *view->render.objects.front().animation;
        const auto &other = *view->render.objects.back().animation;
        if (other.controllerState != 0 || other.playback.clip != 0 || other.playback.fromClip ||
            other.motion.blend || other.motion.fromBlend)
        {
            independent = false;
            return true;
        }
        const auto isTurn = [](const auto &a_blend)
        {
            return a_blend && a_blend->size() == 2 && a_blend->front().clip == 2 &&
                   std::abs(a_blend->front().weight - 0.2f) < 0.001f && a_blend->back().clip == 0 &&
                   std::abs(a_blend->back().weight - 0.8f) < 0.001f;
        };
        const auto &blend = actor.motion.blend;
        const auto clip = actor.playback.clip;
        idle |= actor.controllerState == 0 && clip == 0 && !blend && !actor.playback.fromClip;
        walking |= idle && actor.controllerState == 1 && clip == 1 && blend && blend->size() == 2 &&
                   blend->front().clip == 1 &&
                   std::abs(blend->front().weight - 0.6f) < 0.001f && blend->back().clip == 2 &&
                   std::abs(blend->back().weight - 0.4f) < 0.001f;
        running |= walking && clip == 1 && blend && blend->size() == 1 && blend->front().clip == 2 &&
                   blend->front().weight == 1.0f;
        turning |= running && clip == 1 && isTurn(blend);
        gesture |= turning && actor.controllerState == 2 && clip == 3 && actor.playback.fromClip == 1 &&
                   !blend && isTurn(actor.motion.fromBlend);
        returned |= gesture && actor.controllerState == 0 && clip == 0 && actor.playback.fromClip == 3 && !blend;
        return returned;
    });
    std::printf("Controller debug=%d idle=%d walk=%d run=%d turn=%d gesture=%d return=%d independent=%d\n",
                a_client.is_debugging(), idle, walking, running, turning, gesture, returned, independent);
    return success && returned && independent;
}

/// @brief 速度入力に従って待機→歩行→走行→待機となり、途中の合成比を実際の IPC から取得できること
template<class Wait> bool check_locomotion(PlayClient &a_client, const Wait &a_wait)
{
    bool idle = false;
    bool walk = false;
    bool run = false;
    bool blend = false;
    bool returned = false;
    float intermediate = 0;
    const bool success = a_wait([&]
    {
        const auto *view = a_client.view_snapshot();
        if (!view || view->render.objects.size() != 2 || !view->render.objects.front().animation)
        {
            return false;
        }
        const auto &frame = *view->render.objects.front().animation;
        const auto clip = frame.playback.clip;
        const auto weight = frame.motion.runWeight;
        idle |= view->tick < 40 && clip == 0;
        walk |= idle && view->tick >= 40 && view->tick < 110 && clip == 1 && weight > 0.0f && weight < 1.0f;
        if (view->tick > 65 && view->tick < 85 && clip == 1)
        {
            intermediate = weight;
        }
        run |= walk && view->tick >= 110 && view->tick < 180 && clip == 1 && weight >= 0.999f;
        blend |= frame.playback.fromClip.has_value() && frame.elapsedSeconds < frame.playback.transitionSeconds;
        returned |= run && view->tick > 200 && clip == 0 && weight == 0.0f;
        return view->tick > 215;
    });
    std::printf("Locomotion debug=%d idle=%d walk=%d run=%d return=%d transition=%d weight=%.3f\n",
                a_client.is_debugging(), idle, walk, run, returned, blend, intermediate);
    return success && returned && blend && intermediate > 0.399f && intermediate < 0.401f;
}

/// @brief 空間音響サンプルに Editor と同じ入力を送信し、出力方向・減衰・停止と再開を実測する
template<class Wait> bool check_spatial_audio(PlayClient &a_client, const Wait &a_wait)
{
    using namespace std::chrono;
    if (!a_wait([&]
        {
            const auto *view = a_client.view_snapshot();
            return view && view->tick > 40 && view->hasAudioOutput;
        }))
    {
        return false;
    }
    PlayMeter meter;
    if (!meter.connect(a_client.process_id()))
    {
        std::fprintf(stderr, "SpatialAudio: per-process stereo output meter unavailable\n");
        return false;
    }
    GameInputState input;
    input.set_captured(true);
    const auto press = [&](GameKey a_key)
    {
        input.set_key(a_key, true);
        if (!a_client.submit_input(input.take_frame()).has_value())
        {
            return false;
        }
        input.set_key(a_key, false);
        return a_client.submit_input(input.take_frame()).has_value();
    };
    const auto peak = [&](const char *a_label)
    {
        const auto start = steady_clock::now();
        std::array<float, 2> levels{};
        bool valid = true;
        const bool done = a_wait([&]
        {
            const auto elapsed = steady_clock::now() - start;
            // 切替直後から読み出して前区間のピークを除き、出力の安定後に 2 周分を集計する
            valid &= meter.read(levels);
            if (elapsed < milliseconds(450))
            {
                levels = {};
            }
            return elapsed > milliseconds(1500);
        });
        std::printf("SpatialAudio debug=%d %s L=%.6f R=%.6f\n", a_client.is_debugging(), a_label, levels[0], levels[1]);
        return valid && done ? levels : std::array<float, 2>{-1, -1};
    };
    if (!press(GameKey::B))
    {
        return false;
    }
    const auto right = peak("right");
    const auto move = [&](std::string_view a_object, float a_x)
    {
        math::floatTransform target;
        target.position.x = a_x;
        return a_client.set_transform(a_object, target).has_value();
    };
    if (!move("486495e6-c9cd-4222-af97-0137d3d896d4", -1.0f))
    {
        return false;
    }
    const auto left = peak("left");
    if (!move("c0a5588b-ca7e-430a-9e65-55ea13f061b2", 3.0f))
    {
        return false;
    }
    const auto farLeft = peak("listener moved");
    if (!press(GameKey::Q))
    {
        return false;
    }
    const auto turned = peak("rotated");
    if (!press(GameKey::X))
    {
        return false;
    }
    const auto stopped = peak("stop");
    if (!press(GameKey::R))
    {
        return false;
    }
    const auto resumed = peak("resume");
    if (!press(GameKey::F))
    {
        return false;
    }
    const auto muted = peak("SFX muted");
    if (!press(GameKey::Space))
    {
        return false;
    }
    const auto restored = peak("SFX and BGM");
    if (!press(GameKey::M))
    {
        return false;
    }
    const auto master = peak("Master muted");
    const std::array<float, 2> silence{};
    return right[1] > right[0] && left[0] > left[1] && farLeft[0] > farLeft[1] &&
           farLeft[0] > left[0] * 0.35f && farLeft[0] < left[0] * 0.65f &&
           turned[1] > turned[0] && stopped == silence && resumed[1] > resumed[0] &&
           muted == silence && restored[0] > 0.0f && restored[1] > 0.0f && master == silence;
}
} // namespace cue::tests

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <Assets/AudioDecode.h>
#include <Audio/WindowsAudioSystem.h>
#include <Foundation/Windows/UtfConversion.h>

#include <Windows.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

namespace
{
/// @brief 既定は 1 ms、停止確認用は 4 秒の無音波形。機器やユーザーの音量は変えない
cue::AudioClip sample_clip(std::atomic<bool> &a_read, bool a_long = false)
{
    static constexpr unsigned char k_wave[] = {
        'R', 'I', 'F', 'F', 52, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0,
        1, 0, 1, 0, 64, 31, 0, 0, 128, 62, 0, 0, 2, 0, 16, 0, 'd', 'a', 't', 'a', 16, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    cue::AudioClip clip;
    std::vector<std::byte> wave(a_long ? 44 + 4 * 8000 * 2 : sizeof(k_wave));
    std::memcpy(wave.data(), k_wave, sizeof(k_wave));
    const auto fileBytes = static_cast<std::uint32_t>(wave.size() - 8);
    const auto dataBytes = static_cast<std::uint32_t>(wave.size() - 44);
    std::memcpy(wave.data() + 4, &fileBytes, sizeof(fileBytes));
    std::memcpy(wave.data() + 40, &dataBytes, sizeof(dataBytes));
    clip.size = wave.size();
    clip.read = [&a_read, wave = std::move(wave)](std::uint64_t a_offset, std::size_t a_size, std::stop_token)
    {
        using readResult = cue::Result<std::vector<std::byte>>;
        if (a_offset > wave.size() || a_size > wave.size() - a_offset)
        {
            return readResult::failure({cue::ErrorCategory::InvalidArgument, "Test.audio.range"});
        }
        std::vector<std::byte> bytes(a_size);
        std::memcpy(bytes.data(), wave.data() + a_offset, a_size);
        a_read.store(true);
        return readResult::success(std::move(bytes));
    };
    return clip;
}

/// @brief 出力機器を開かずに実行時の範囲判定を確認し、同じ既存の無音 WAV を Cook 試験に渡す
int check_loop(const std::filesystem::path &a_file)
{
    std::atomic<bool> read{false};
    auto clip = sample_clip(read);
    clip.loopStartFrame = 1;
    const auto wave = cue::audio::decode_wave(clip, {});
    if (!wave.has_value() || wave.try_value()->loop.begin != 1 || wave.try_value()->loop.end != 8)
    {
        return 1;
    }
    clip.loopStartFrame = 8;
    const auto rejected = cue::audio::decode_wave(clip, {});
    if (rejected.has_value() || rejected.try_error()->operation != "Audio.clip.loop_range")
    {
        return 2;
    }
    const auto &file = wave.try_value()->file;
    std::ofstream output(a_file, std::ios::binary);
    output.write(reinterpret_cast<const char *>(file.data()), static_cast<std::streamsize>(file.size()));
    output.close();
    return output ? 0 : 3;
}

/// @brief 未接続の場合だけ Skip。出力の切替・復帰と再生中の資源解放を検証する
int check_endpoints()
{
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    Microsoft::WRL::ComPtr<IMMDeviceCollection> outputs;
    UINT count = 0;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(enumerator.GetAddressOf()))) ||
        FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, outputs.GetAddressOf())) ||
        FAILED(outputs->GetCount(&count)))
    {
        return 1;
    }
    if (count == 0)
    {
        return 77;
    }
    std::atomic<bool> read{false};
    std::atomic<bool> failed{false};
    std::atomic<bool> pooledRead{false};
    std::atomic<bool> loading{false};
    std::atomic<bool> resume{false};
    auto created = cue::create_windows_audio_system(
        [&](std::string_view a_id, std::stop_token a_stop)
        {
            if (a_id == "delayed")
            {
                loading.store(true);
                while (!resume.load() && !a_stop.stop_requested())
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            const bool pooled = a_id.starts_with("pooled-");
            return cue::Result<cue::AudioClip>::success(sample_clip(pooled ? pooledRead : read, pooled));
        },
        [&failed](const cue::Error &a_error)
        {
            std::fprintf(stderr, "%s\n", a_error.operation.c_str());
            failed.store(true);
        });
    if (!created.has_value())
    {
        std::fprintf(stderr, "%s\n", created.try_error()->operation.c_str());
        return 2;
    }
    auto audio = std::move(*created.try_value());
    if (audio->select_output("NonexistentEndpoint").has_value() || !audio->has_output())
    {
        return 3;
    }
    for (UINT i = 0; i < count; ++i)
    {
        Microsoft::WRL::ComPtr<IMMDevice> device;
        LPWSTR id = nullptr;
        if (FAILED(outputs->Item(i, device.GetAddressOf())) || FAILED(device->GetId(&id)))
        {
            return 4;
        }
        const auto endpoint = cue::utf16_to_utf8(id);
        CoTaskMemFree(id);
        read.store(false);
        if (!endpoint.has_value() || !audio->select_output(*endpoint.try_value()).has_value() ||
            !audio->play("test-wave-" + std::to_string(i), cue::AudioBus::Bgm, true).has_value())
        {
            return 5;
        }
        for (int poll = 0; poll < 500 && !read.load(); ++poll)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (!read.load() || failed.load())
        {
            return 6;
        }
    }
    if (!audio->select_output({}).has_value() || !audio->has_output())
    {
        return 7;
    }
    // 再生中の 3D 音源の移動、ミキサーの更新、Scene 退出を繰り返す。無音 WAV は機器の音量を変えない
    // 同時 BGM 枠より多くの異なる ID を順番に渡し、旧 Voice を残すと検出できるようにする
    for (unsigned index = 0; index < 6; ++index)
    {
        cue::AudioScene scene;
        auto &source = scene.emitters.emplace_back();
        source.id = {1, index, 1, 0};
        source.clipId = "spatial-wave-" + std::to_string(index);
        source.settings.isSpatial = true;
        source.pose.position = {3, 0, 0};
        read.store(false);
        if (!audio->submit_scene(scene).has_value())
        {
            return 9;
        }
        for (int poll = 0; poll < 500 && !read.load(); ++poll)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (!read.load() || failed.load())
        {
            return 10;
        }
        scene.listener.position = {4, 0, 0};
        scene.mixer.gain[1] = 0.25f;
        if (!audio->submit_scene(scene).has_value())
        {
            return 11;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (!audio->submit_scene({}).has_value() || failed.load())
        {
            return 12;
        }
    }
    // 旧貸出の読込が終わらない間に再生待ちを埋め、返却直後に新しい音を登録する
    std::stop_source previous;
    if (!audio->play_sfx("delayed", 1.0f, previous.get_token()).has_value())
    {
        return 13;
    }
    for (int poll = 0; poll < 500 && !loading.load(); ++poll)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    bool full = false;
    for (int i = 0; i < 128 && loading.load(); ++i)
    {
        auto queued = audio->play_sfx("unused", 1.0f, previous.get_token());
        if (!queued.has_value())
        {
            full = queued.try_error()->operation == "Audio.play.queue_full";
            break;
        }
    }
    previous.request_stop();
    const auto accepted = audio->play("next", cue::AudioBus::Sfx, false, 1.0f);
    resume.store(true);
    if (!full || !accepted.has_value())
    {
        return 14;
    }
    // 同時再生枠を超える回数を自然終了より短い間隔で繰り返し、停止漏れを検出する
    for (unsigned index = 0; index < 36; ++index)
    {
        std::stop_source owner;
        pooledRead.store(false);
        if (!audio->play_sfx("pooled-" + std::to_string(index), 1.0f, owner.get_token()).has_value())
        {
            return 15;
        }
        for (int poll = 0; poll < 500 && !pooledRead.load() && !failed.load(); ++poll)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (!pooledRead.load() || failed.load())
        {
            return 16;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        owner.request_stop();
    }
    std::printf("Active output endpoints: %u\n", count);
    audio.reset();
    return failed.load() ? 8 : 0;
}
} // namespace

/// @brief 範囲検証と実機出力を独立して実行する
int wmain(int a_count, wchar_t **a_arguments)
{
    if (a_count == 3 && std::wstring_view(a_arguments[1]) == L"--check-loop")
    {
        return check_loop(a_arguments[2]);
    }
    if (a_count != 1)
    {
        return 10;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
    {
        return 9;
    }
    const int status = check_endpoints();
    CoUninitialize();
    return status;
}

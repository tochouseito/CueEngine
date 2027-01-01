#include <Audio/WindowsAudioSystem.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <deque>
#include <exception>
#include <future>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <Windows.h>
#include <wrl/client.h>
#include <xaudio2.h>

#include <Assets/AudioDecode.h>
#include <Foundation/Windows/UtfConversion.h>

#include "SpatialAudio.h"

namespace cue
{
namespace
{
constexpr auto k_busCount = 3;
constexpr std::size_t k_bgmVoices = 4;
constexpr std::size_t k_sfxVoices = 28;
constexpr std::size_t k_pendingLimit = 64;
constexpr auto k_streamFrames = 4096;
constexpr auto k_streamBuffers = 3;
constexpr std::size_t k_cachedWaves = 4;
constexpr std::size_t k_cachedWaveBytes = 2 * 1024 * 1024;

/// @brief 検証済み PCM をデバイスの形式に変換し、Windows 固有の型を出力処理に閉じ込める
[[nodiscard]] WAVEFORMATEX make_format(const audio::PcmFormat &a_pcm) noexcept
{
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = static_cast<WORD>(a_pcm.channels);
    format.nSamplesPerSec = a_pcm.sampleRate;
    format.wBitsPerSample = static_cast<WORD>(a_pcm.bitsPerSample);
    format.nBlockAlign = static_cast<WORD>(a_pcm.frame_bytes());
    format.nAvgBytesPerSec = a_pcm.sampleRate * format.nBlockAlign;
    return format;
}

template <typename Voice> struct VoiceDeleter
{
    /// @brief XAudio2 が Callback と音声データを使い終えるまで待って Voice を破棄する
    void operator()(Voice *a_voice) const noexcept
    {
        a_voice->DestroyVoice();
    }
};

template <typename Voice> using voiceOwner = std::unique_ptr<Voice, VoiceDeleter<Voice>>;

struct HandleDeleter
{
    /// @brief Thread と Callback が終了した後に Event Handle を閉じる
    void operator()(HANDLE a_handle) const noexcept
    {
        CloseHandle(a_handle);
    }
};

using eventOwner = std::unique_ptr<void, HandleDeleter>;

/// @brief XAudio2 のデバイス失敗を共通 Error に置く
[[nodiscard]] Error audio_error(const char *a_operation, HRESULT a_status)
{
    return {ErrorCategory::PlatformFailure, a_operation, static_cast<std::int64_t>(a_status)};
}

/// @brief 不正な列挙値を Bus 配列に渡す前に検証する
[[nodiscard]] bool is_mix_bus(AudioBus a_bus) noexcept
{
    return a_bus == AudioBus::Bgm || a_bus == AudioBus::Sfx;
}

/// @brief Mixer の設定値は有限の線形ゲインとして受け付ける
[[nodiscard]] bool is_valid_gain(float a_gain) noexcept
{
    return std::isfinite(a_gain) && a_gain >= 0.0f && a_gain <= 1.0f;
}

/// @brief 初期化した COM は同じ音声処理 Thread で終了する
class ComApartment final
{
  public:
    /// @brief XAudio2 が使う COM の Apartment をスレッドに結び付ける
    ComApartment() : status(CoInitializeEx(nullptr, COINIT_MULTITHREADED))
    {
    }

    /// @brief COM の初期化が成功した分だけ参照を解放する
    ~ComApartment()
    {
        if (SUCCEEDED(status))
        {
            CoUninitialize();
        }
    }

    const HRESULT status;
};

/// @brief 空き PCM Buffer とエラーを Audio Thread に通知する XAudio2 Callback
class SourceCallback final : public IXAudio2VoiceCallback
{
  public:
    /// @brief Event はこの Callback を登録した Voice より長く保持される
    explicit SourceCallback(HANDLE a_wake) noexcept : m_wake(a_wake)
    {
    }

    /// @brief Wave Buffer を再利用可能にし、音声 I/O を担当する Thread を起こす
    void STDMETHODCALLTYPE OnBufferEnd(void *a_context) noexcept override
    {
        static_cast<std::atomic<bool> *>(a_context)->store(true, std::memory_order_release);
        SetEvent(m_wake);
    }

    /// @brief デバイスによる Voice 単位の失敗を処理 Thread へ渡す
    void STDMETHODCALLTYPE OnVoiceError(void *, HRESULT a_error) noexcept override
    {
        status.store(a_error, std::memory_order_release);
        SetEvent(m_wake);
    }

    /// @brief PCM の読み込みは XAudio2 Thread の外で行う
    void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) noexcept override
    {
    }
    /// @brief XAudio2 の処理区間終了で追加処理を行わない
    void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() noexcept override
    {
    }
    /// @brief 停止と PCM 回収は Buffer 完了に合わせる
    void STDMETHODCALLTYPE OnStreamEnd() noexcept override
    {
    }
    /// @brief Buffer 開始時は所有状態が変わらない
    void STDMETHODCALLTYPE OnBufferStart(void *) noexcept override
    {
    }
    /// @brief PCM WAV のループは XAudio2 が継続する
    void STDMETHODCALLTYPE OnLoopEnd(void *) noexcept override
    {
    }

    std::atomic<HRESULT> status{S_OK};

  private:
    HANDLE m_wake;
};

/// @brief デバイス消失などエンジン全体のエラーを処理 Thread へ渡す
class EngineCallback final : public IXAudio2EngineCallback
{
  public:
    /// @brief COM と出力の解放が終わるまで通知先 Event を借用する
    explicit EngineCallback(HANDLE a_wake) noexcept : m_wake(a_wake)
    {
    }

    /// @brief Source Voice の処理状態は Voice Callback で扱う
    void STDMETHODCALLTYPE OnProcessingPassStart() noexcept override
    {
    }
    /// @brief エンジンの処理区間終了で追加処理を行わない
    void STDMETHODCALLTYPE OnProcessingPassEnd() noexcept override
    {
    }
    /// @brief デバイスが処理を続けられない場合に待機を解除する
    void STDMETHODCALLTYPE OnCriticalError(HRESULT a_error) noexcept override
    {
        status.store(a_error, std::memory_order_release);
        SetEvent(m_wake);
    }

    std::atomic<HRESULT> status{S_OK};

  private:
    HANDLE m_wake;
};

struct StreamBuffer final
{
    std::vector<std::uint8_t> pcm;
    std::atomic<bool> isFree{true};
};

struct StreamPlayback final
{
    std::unique_ptr<audio::VorbisStream> decoder;
    std::array<StreamBuffer, k_streamBuffers> buffers;
    std::size_t nextBuffer = 0;
};

/// @brief 停止通知では XAudio2 に触れず、Voice を所有する Thread を起こす
struct WakeOnStop final
{
    HANDLE wake;
    /// @brief Playback の破棄で通知が解除されるまで Audio System の Event を借りる
    void operator()() const noexcept
    {
        SetEvent(wake);
    }
};

struct Playback final
{
    /// @brief 保持アドレスを固定し、XAudio2 に渡す Callback を一緒に所有する
    Playback(std::string a_clipId, AudioBus a_bus, HANDLE a_wake)
        : clipId(std::move(a_clipId)), bus(a_bus), callback(a_wake)
    {
    }

    std::string clipId;
    AudioBus bus;
    std::optional<AudioSourceId> source;
    std::stop_token owner;
    std::optional<std::stop_callback<WakeOnStop>> wakeOnStop;
    std::uint32_t channels = 0;
    std::shared_ptr<const audio::WaveData> wave;
    std::atomic<bool> hasWaveEnded{false};
    std::unique_ptr<StreamPlayback> stream;
    SourceCallback callback;
    // Voice を先に破棄し、PCM と Callback のアドレスを DestroyVoice の完了まで有効にする
    voiceOwner<IXAudio2SourceVoice> voice;
};

struct PlayRequest final
{
    std::string clipId;
    AudioBus bus;
    bool isLooping;
    float gain;
    std::optional<AudioSourceId> source;
    std::stop_token owner;
    std::string location;
};

/// @brief 一度停止した Voice は古い Entity や再生世代に戻さない
[[nodiscard]] const AudioEmitter *find_source(const AudioScene &a_scene, AudioSourceId a_id)
{
    const auto found = std::ranges::find(a_scene.emitters, a_id, &AudioEmitter::id);
    return found == a_scene.emitters.end() ? nullptr : &*found;
}

struct CachedWave final
{
    std::string clipId;
    std::shared_ptr<const audio::WaveData> wave;
};

/// @brief Mixer とデバイスを一つの Audio Thread に閉じ込める
class Output final
{
  public:
    /// @brief 切替中に新旧の機器から届くエラーを混同しないよう、Callback を個別に所有する
    explicit Output(HANDLE a_wake) : callback(a_wake)
    {
    }

    /// @brief Source、Submix、Master、XAudio2 の順に解放する
    ~Output()
    {
        voices.clear();
        bgm.reset();
        sfx.reset();
        master.reset();
        if (isCallbackRegistered)
        {
            engine->UnregisterForCallbacks(&callback);
        }
    }

    /// @brief 指定された Windows 出力へつながる Master とカテゴリ別 Submix を作成する
    [[nodiscard]] Result<void> initialize(const wchar_t *a_deviceId = nullptr)
    {
        auto status = XAudio2Create(engine.GetAddressOf(), 0, XAUDIO2_DEFAULT_PROCESSOR);
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.XAudio2Create", status));
        }
        status = engine->RegisterForCallbacks(&callback);
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.RegisterForCallbacks", status));
        }
        isCallbackRegistered = true;
        IXAudio2MasteringVoice *masteringVoice = nullptr;
        status = engine->CreateMasteringVoice(&masteringVoice, XAUDIO2_DEFAULT_CHANNELS,
                                              XAUDIO2_DEFAULT_SAMPLERATE, 0, a_deviceId);
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.CreateMasteringVoice", status));
        }
        master.reset(masteringVoice);
        XAUDIO2_VOICE_DETAILS details{};
        master->GetVoiceDetails(&details);
        DWORD mask = 0;
        const auto queried = master->GetChannelMask(&mask);
        spatialStatus = FAILED(queried) ? queried : spatial.initialize(mask, details.InputChannels);
        status = create_submix(details, bgm);
        if (SUCCEEDED(status))
        {
            status = create_submix(details, sfx);
        }
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.CreateSubmixVoice", status));
        }
        voices.reserve(k_bgmVoices + k_sfxVoices);
        return Result<void>::success();
    }

    /// @brief Master とカテゴリのゲインは既存の Source にも反映する
    [[nodiscard]] Result<void> apply_gains(const std::array<float, k_busCount> &a_gains)
    {
        // 同一 Operation Set を Commit し、三つの変更を同じ処理区間で適用する
        constexpr UINT32 k_operation = 1;
        auto status = master->SetVolume(a_gains[0], k_operation);
        if (SUCCEEDED(status))
        {
            status = bgm->SetVolume(a_gains[1], k_operation);
        }
        if (SUCCEEDED(status))
        {
            status = sfx->SetVolume(a_gains[2], k_operation);
        }
        if (SUCCEEDED(status))
        {
            status = engine->CommitChanges(k_operation);
        }
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.SetVolume", status));
        }
        return Result<void>::success();
    }

    /// @brief 指定した Bus だけに送る Source Voice を作り、PCM より先に解放する Owner へ渡す
    [[nodiscard]] Result<void> create_voice(Playback &a_playback, const WAVEFORMATEX &a_format, float a_gain)
    {
        IXAudio2Voice *sendTo = a_playback.bus == AudioBus::Bgm ? bgm.get() : sfx.get();
        XAUDIO2_SEND_DESCRIPTOR send{0, sendTo};
        const XAUDIO2_VOICE_SENDS sends{1, &send};
        IXAudio2SourceVoice *source = nullptr;
        auto status =
            engine->CreateSourceVoice(&source, &a_format, 0, XAUDIO2_DEFAULT_FREQ_RATIO, &a_playback.callback, &sends);
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.CreateSourceVoice", status));
        }
        a_playback.voice.reset(source);
        a_playback.channels = a_format.nChannels;
        status = source->SetVolume(a_gain);
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.Source.SetVolume", status));
        }
        return Result<void>::success();
    }

    /// @brief 盤面の最新姿勢を反映する。非空間音は元のステレオ配置のまま再生する
    [[nodiscard]] Result<void> apply_source(Playback &a_voice, const AudioScene &a_scene,
                                            const AudioEmitter &a_source)
    {
        auto status = a_voice.voice->SetVolume(a_source.gain);
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.Source.SetVolume", status));
        }
        if (!a_source.settings.isSpatial || FAILED(spatialStatus))
        {
            return Result<void>::success();
        }
        std::array<float, XAUDIO2_MAX_AUDIO_CHANNELS * 2> matrix{};
        const auto channels = spatial.channels();
        if (channels > XAUDIO2_MAX_AUDIO_CHANNELS || (a_voice.channels != 1 && a_voice.channels != 2) ||
            !spatial.calculate(a_scene.listener, a_source, std::span(matrix).first(channels)))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Audio.Source.spatial"});
        }
        // ステレオ素材も点音源として扱えるよう、左右を平均してから各出力へ分配する
        if (a_voice.channels == 2)
        {
            for (std::size_t i = channels; i > 0; --i)
            {
                const float gain = matrix[i - 1] * 0.5f;
                matrix[(i - 1) * 2] = gain;
                matrix[(i - 1) * 2 + 1] = gain;
            }
        }
        auto *sendTo = a_voice.bus == AudioBus::Bgm ? bgm.get() : sfx.get();
        status = a_voice.voice->SetOutputMatrix(sendTo, a_voice.channels, channels, matrix.data());
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.Source.SetOutputMatrix", status));
        }
        return Result<void>::success();
    }

    audio::SpatialAudio spatial;
    HRESULT spatialStatus = E_FAIL;
    std::shared_ptr<const AudioScene> scene;
    EngineCallback callback;
    Microsoft::WRL::ComPtr<IXAudio2> engine;
    voiceOwner<IXAudio2MasteringVoice> master;
    voiceOwner<IXAudio2SubmixVoice> bgm;
    voiceOwner<IXAudio2SubmixVoice> sfx;
    std::vector<std::unique_ptr<Playback>> voices;
    bool isCallbackRegistered = false;

  private:
    /// @brief Master と同じ出力 Format を選び、出力変換を Source 側にまとめる
    [[nodiscard]] HRESULT create_submix(const XAUDIO2_VOICE_DETAILS &a_format, voiceOwner<IXAudio2SubmixVoice> &a_owner)
    {
        IXAudio2SubmixVoice *submix = nullptr;
        const auto status = engine->CreateSubmixVoice(&submix, a_format.InputChannels, a_format.InputSampleRate);
        if (SUCCEEDED(status))
        {
            a_owner.reset(submix);
        }
        return status;
    }
};

/// @brief Buffer を Voice のキューへ送り、WAV のループ範囲をサンプル単位で指定する
[[nodiscard]] Result<void> submit_wave(Playback &a_playback, bool a_isLooping)
{
    const auto &wave = *a_playback.wave;
    XAUDIO2_BUFFER buffer{};
    buffer.AudioBytes = static_cast<UINT32>(wave.sampleSize);
    buffer.pAudioData = reinterpret_cast<const BYTE *>(wave.file.data() + wave.sampleOffset);
    buffer.pContext = &a_playback.hasWaveEnded;
    if (a_isLooping)
    {
        buffer.LoopBegin = static_cast<UINT32>(wave.loop.begin);
        buffer.LoopLength = static_cast<UINT32>(wave.loop.end - wave.loop.begin);
        buffer.LoopCount = XAUDIO2_LOOP_INFINITE;
    }
    else
    {
        buffer.Flags = XAUDIO2_END_OF_STREAM;
    }
    const auto status = a_playback.voice->SubmitSourceBuffer(&buffer);
    if (FAILED(status))
    {
        return Result<void>::failure(audio_error("Audio.wave.SubmitSourceBuffer", status));
    }
    return Result<void>::success();
}

/// @brief 完了した Stream Buffer だけを再使用し、リング順序で PCM を送る
[[nodiscard]] Result<void> refill_stream(Playback &a_playback)
{
    auto &stream = *a_playback.stream;
    for (std::size_t count = 0; count < stream.buffers.size() && !stream.decoder->has_ended(); ++count)
    {
        auto &slot = stream.buffers[stream.nextBuffer];
        if (!slot.isFree.load(std::memory_order_acquire))
        {
            break;
        }
        auto result = stream.decoder->read(slot.pcm);
        if (auto *error = result.try_error())
        {
            return Result<void>::failure(std::move(*error));
        }
        XAUDIO2_BUFFER buffer{};
        buffer.AudioBytes = static_cast<UINT32>(result.take_value());
        buffer.Flags = stream.decoder->has_ended() ? XAUDIO2_END_OF_STREAM : 0;
        buffer.pAudioData = slot.pcm.data();
        buffer.pContext = &slot.isFree;
        slot.isFree.store(false, std::memory_order_relaxed);
        const auto status = a_playback.voice->SubmitSourceBuffer(&buffer);
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.vorbis.SubmitSourceBuffer", status));
        }
        stream.nextBuffer = (stream.nextBuffer + 1) % stream.buffers.size();
    }
    return Result<void>::success();
}

/// @brief Decoder と XAudio2 の両方が使用を終えた Voice を判定する
[[nodiscard]] bool has_played(const Playback &a_playback)
{
    if (!a_playback.stream)
    {
        return a_playback.hasWaveEnded.load(std::memory_order_acquire);
    }
    const auto &stream = *a_playback.stream;
    return stream.decoder->has_ended() &&
           std::ranges::all_of(stream.buffers, [](const StreamBuffer &a_buffer)
                               { return a_buffer.isFree.load(std::memory_order_acquire); });
}

class WindowsAudioSystem final : public IAudioSystem
{
    struct OutputRequest final
    {
        std::wstring id;
        std::promise<Result<void>> done;
    };

  public:
    /// @brief Host から借用する ResourceManager への Callback を所有する
    WindowsAudioSystem(eventOwner a_wake, AudioClipLoader a_loader, AudioDiagnostic a_diagnostic)
        : m_wake(std::move(a_wake)), m_loader(std::move(a_loader)),
          m_diagnostic(std::move(a_diagnostic))
    {
    }

    /// @brief デコードを取り消し、音声 Thread の資源解放が終わるまで待つ
    ~WindowsAudioSystem() noexcept override
    {
        if (m_thread.joinable())
        {
            m_thread.request_stop();
            SetEvent(m_wake.get());
            m_thread.join();
        }
    }

    /// @brief デバイス初期化結果が確定してから利用側へ返す
    [[nodiscard]] Result<void> start()
    {
        std::promise<Result<void>> ready;
        auto initialized = ready.get_future();
        try
        {
            m_thread =
                std::jthread([this, ready = std::move(ready)](std::stop_token a_stop) mutable { run(a_stop, ready); });
            return initialized.get();
        }
        catch (const std::exception &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "Audio.worker.start"});
        }
    }

    /// @brief 音声 Thread が出力停止を確認した時点で無音の状態を返す
    [[nodiscard]] bool has_output() const noexcept override
    {
        return m_isReady.load(std::memory_order_acquire);
    }

    /// @brief Voice 作成を内部へ委ね、Scene や Script をファイル I/O で待たせない
    [[nodiscard]] Result<void> play(std::string_view a_clipId, AudioBus a_bus, bool a_isLooping, float a_gain) override
    {
        return enqueue_play(a_clipId, a_bus, a_isLooping, a_gain, {});
    }

    /// @brief 読み込み待ちから再生終了まで貸出元の停止を監視する
    [[nodiscard]] Result<void> play_sfx(std::string_view a_clipId, float a_gain, std::stop_token a_owner) override
    {
        return enqueue_play(a_clipId, AudioBus::Sfx, false, a_gain, std::move(a_owner));
    }

    /// @brief 同じ音源を再生中の別の Voice に停止要求を送らない
    [[nodiscard]] Result<void> play_owned(std::string_view a_clipId, AudioBus a_bus, bool a_loop, float a_gain,
                                          std::stop_token a_owner, std::string_view a_location) override
    {
        return enqueue_play(a_clipId, a_bus, a_loop, a_gain, std::move(a_owner), a_location);
    }

    /// @brief 常駐音は停止元なしで、個体に属する音は貸出ごとの停止元で登録する
    [[nodiscard]] Result<void> enqueue_play(std::string_view a_clipId, AudioBus a_bus, bool a_isLooping,
                                             float a_gain, std::stop_token a_owner, std::string_view a_location = {})
    {
        if (a_clipId.empty() || !is_mix_bus(a_bus) || !is_valid_gain(a_gain))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Audio.play.arguments"});
        }
        std::scoped_lock lock(m_mutex);
        if (!has_output() || a_owner.stop_requested())
        {
            // 出力のない Session では再生を蓄積せず、ゲームの進行だけを続ける
            return Result<void>::success();
        }
        // 読込中に停止された貸出の要求は、新しい貸出の枠を消費させない
        if (m_requests.size() == k_pendingLimit)
        {
            std::erase_if(m_requests, [](const PlayRequest &a_request) { return a_request.owner.stop_requested(); });
        }
        if (m_requests.size() == k_pendingLimit)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Audio.play.queue_full"});
        }
        m_requests.push_back({std::string(a_clipId), a_bus, a_isLooping, a_gain, std::nullopt, std::move(a_owner),
                              std::string(a_location)});
        SetEvent(m_wake.get());
        return Result<void>::success();
    }

    /// @brief 位置更新で曲を先頭から再生しないよう、新しい ID だけを読み込みキューに追加する
    [[nodiscard]] Result<void> submit_scene(const AudioScene &a_scene) override
    {
        if (!a_scene.mixer.valid() || std::ranges::any_of(a_scene.emitters, [](const AudioEmitter &a_source)
            { return a_source.clipId.empty() || !a_source.settings.valid() || !is_valid_gain(a_source.gain); }))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Audio.scene.arguments"});
        }
        try
        {
            std::scoped_lock lock(m_mutex);
            if (!has_output() || (m_scene && *m_scene == a_scene))
            {
                return Result<void>::success();
            }
            auto next = std::make_shared<const AudioScene>(a_scene);
            bool overflow = false;
            const bool changed = !m_scene || !std::ranges::equal(m_scene->emitters, next->emitters,
                std::ranges::equal_to{}, &AudioEmitter::id, &AudioEmitter::id);
            if (changed)
            {
                // 失敗時に前のキューを保つ。読み込み中の音源は再生直前にも所有者を検証する
                auto pending = m_requests;
                std::erase_if(pending, [&](const PlayRequest &a_request)
                {
                    return a_request.owner.stop_requested() ||
                           (a_request.source && !find_source(*next, *a_request.source));
                });
                for (const auto &source : next->emitters)
                {
                    if (!m_scene || !find_source(*m_scene, source.id))
                    {
                        if (pending.size() == k_pendingLimit)
                        {
                            // 過負荷で新規音源を落とす場合も、退場済みのループ音を残さない
                            overflow = true;
                            break;
                        }
                        pending.push_back({source.clipId, source.settings.bus, source.isLooping, source.gain, source.id});
                    }
                }
                m_requests.swap(pending);
            }
            m_hasGains |= !m_scene || m_scene->mixer != next->mixer;
            m_scene = std::move(next);
            SetEvent(m_wake.get());
            if (overflow)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "Audio.scene.queue_full"});
            }
            return Result<void>::success();
        }
        catch (...)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "Audio.scene.allocate"});
        }
    }

    /// @brief 出力交換は音声 Thread 上で行い、成功または失敗が確定してから復帰する
    [[nodiscard]] Result<void> select_output(std::string_view a_deviceId) override
    {
        if (a_deviceId.find('\0') != std::string_view::npos)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Audio.output.id"});
        }
        if (m_thread.get_id() == std::this_thread::get_id())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Audio.output.callback"});
        }
        try
        {
            auto id = utf8_to_utf16(a_deviceId);
            if (!id.has_value())
            {
                return Result<void>::failure(*id.try_error());
            }
            auto request = std::make_unique<OutputRequest>();
            request->id = std::move(*id.try_value());
            auto done = request->done.get_future();
            {
                std::scoped_lock lock(m_mutex);
                if (!has_output() || m_pendingOutput)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "Audio.output.unavailable"});
                }
                m_pendingOutput = std::move(request);
                SetEvent(m_wake.get());
            }
            return done.get();
        }
        catch (const std::exception &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "Audio.output.switch"});
        }
    }

    /// @brief 同じ Bus へ続けて届いた値は最新の値を適用する
    [[nodiscard]] Result<void> set_volume(AudioBus a_bus, float a_gain) override
    {
        if ((!is_mix_bus(a_bus) && a_bus != AudioBus::Master) || !is_valid_gain(a_gain))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Audio.volume.arguments"});
        }
        std::scoped_lock lock(m_mutex);
        if (!has_output())
        {
            return Result<void>::success();
        }
        m_gains[static_cast<std::size_t>(a_bus)] = a_gain;
        m_hasGains = true;
        SetEvent(m_wake.get());
        return Result<void>::success();
    }

  private:
    /// @brief 処理 Thread 外の診断先の失敗を音声 Thread に伝播させない
    void diagnose(const Error &a_error) const noexcept
    {
        if (m_diagnostic)
        {
            try
            {
                m_diagnostic(a_error);
            }
            catch (...)
            {
                // ログ出力先が停止していても Voice とデバイスの回収を進める
            }
        }
    }

    /// @brief Asset ID を診断に含め、エンコードや I/O 失敗を対象音源まで特定できるようにする
    void diagnose_clip(Error a_error, const std::string &a_clipId) const
    {
        a_error.operation += " [" + a_clipId + "]";
        diagnose(a_error);
    }

    /// @brief Source 単位でエラーを確定し、他の再生を止めずに回収する
    void update_voices(Output &a_output, std::stop_token a_stop)
    {
        std::erase_if(a_output.voices,
                      [this, a_stop](const std::unique_ptr<Playback> &a_playback)
                      {
                          if (a_playback->owner.stop_requested())
                          {
                              return true;
                          }
                          const auto status = a_playback->callback.status.load(std::memory_order_acquire);
                          if (FAILED(status))
                          {
                              diagnose_clip(audio_error("Audio.OnVoiceError", status), a_playback->clipId);
                              return true;
                          }
                          if (a_playback->stream && !a_stop.stop_requested())
                          {
                              auto refill = refill_stream(*a_playback);
                              if (auto *error = refill.try_error())
                              {
                                  if (!a_stop.stop_requested())
                                  {
                                      diagnose_clip(std::move(*error), a_playback->clipId);
                                  }
                                  return true;
                              }
                          }
                          return has_played(*a_playback);
                      });
    }

    /// @brief Wave が再生中か Cache にあれば同じ PCM を借りる
    [[nodiscard]] std::shared_ptr<const audio::WaveData> find_wave(const Output &a_output,
                                                                   const std::string &a_clipId) const
    {
        for (const auto &entry : m_waves)
        {
            if (entry.clipId == a_clipId)
            {
                return entry.wave;
            }
        }
        for (const auto &playback : a_output.voices)
        {
            if (playback->clipId == a_clipId)
            {
                return playback->wave;
            }
        }
        return {};
    }

    /// @brief 少量の WAV だけを Cache に残し、連続する効果音の I/O を抑える
    void cache_wave(const Playback &a_playback)
    {
        if (a_playback.wave->file.size() <= k_cachedWaveBytes)
        {
            m_waves[m_nextWave] = {a_playback.clipId, a_playback.wave};
            m_nextWave = (m_nextWave + 1) % m_waves.size();
        }
    }

    /// @brief PCM の保存方式を決め、確保した Buffer と Voice を最初の再生分まで準備する
    [[nodiscard]] Result<void> prepare(Output &a_output, Playback &a_playback, const PlayRequest &a_request,
                                       std::stop_token a_stop)
    {
        a_playback.wave = find_wave(a_output, a_request.clipId);
        if (!a_playback.wave)
        {
            auto read = m_loader(a_request.clipId, a_stop);
            if (auto *error = read.try_error())
            {
                return Result<void>::failure(std::move(*error));
            }
            auto clip = read.take_value();
            if (clip.encoding == AudioEncoding::OggVorbis)
            {
                auto decoder = audio::VorbisStream::open(std::move(clip), a_request.isLooping, a_stop);
                if (auto *error = decoder.try_error())
                {
                    return Result<void>::failure(std::move(*error));
                }
                a_playback.stream = std::make_unique<StreamPlayback>();
                a_playback.stream->decoder = decoder.take_value();
            }
            else
            {
                auto wave = audio::decode_wave(clip, a_stop);
                if (auto *error = wave.try_error())
                {
                    return Result<void>::failure(std::move(*error));
                }
                a_playback.wave = std::make_shared<audio::WaveData>(wave.take_value());
                cache_wave(a_playback);
            }
        }
        const auto &pcm = a_playback.stream ? a_playback.stream->decoder->format() : a_playback.wave->format;
        const auto format = make_format(pcm);
        auto created = a_output.create_voice(a_playback, format, a_request.gain);
        if (!created.has_value())
        {
            return created;
        }
        if (a_playback.stream)
        {
            for (auto &buffer : a_playback.stream->buffers)
            {
                buffer.pcm.resize(k_streamFrames * format.nBlockAlign);
            }
            return refill_stream(a_playback);
        }
        return submit_wave(a_playback, a_request.isLooping);
    }

    /// @brief カテゴリ別の上限を超えない範囲で、新規再生を既存の Voice と独立して開始する
    [[nodiscard]] Result<void> play_now(Output &a_output, const PlayRequest &a_request, std::stop_token a_stop)
    {
        if (a_request.owner.stop_requested())
        {
            return Result<void>::success();
        }
        const auto active = std::ranges::count_if(a_output.voices, [&a_request](const auto &a_playback)
                                                  { return a_playback->bus == a_request.bus; });
        const auto limit = a_request.bus == AudioBus::Bgm ? k_bgmVoices : k_sfxVoices;
        if (static_cast<std::size_t>(active) >= limit)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Audio.play.voice_limit"});
        }
        auto playback = std::make_unique<Playback>(a_request.clipId, a_request.bus, m_wake.get());
        auto prepared = prepare(a_output, *playback, a_request, a_stop);
        if (a_request.owner.stop_possible())
        {
            playback->owner = a_request.owner;
            playback->wakeOnStop.emplace(playback->owner, WakeOnStop{m_wake.get()});
            if (playback->owner.stop_requested())
            {
                return Result<void>::success();
            }
        }
        if (!prepared.has_value() || a_stop.stop_requested())
        {
            return prepared;
        }
        if (a_request.source)
        {
            std::shared_ptr<const AudioScene> scene;
            {
                std::scoped_lock lock(m_mutex);
                scene = m_scene;
            }
            const auto *source = scene ? find_source(*scene, *a_request.source) : nullptr;
            if (!source)
            {
                return Result<void>::success();
            }
            playback->source = a_request.source;
            auto applied = a_output.apply_source(*playback, *scene, *source);
            if (!applied.has_value())
            {
                return applied;
            }
        }
        const auto status = playback->voice->Start();
        if (FAILED(status))
        {
            return Result<void>::failure(audio_error("Audio.Source.Start", status));
        }
        a_output.voices.push_back(std::move(playback));
        return Result<void>::success();
    }

    /// @brief キューのロックを I/O・デコード・XAudio2 呼び出しへ持ち越さずに要求を受け取る
    void take_requests(std::optional<PlayRequest> &a_play, std::optional<std::array<float, k_busCount>> &a_gains,
                       std::shared_ptr<const AudioScene> &a_scene)
    {
        std::scoped_lock lock(m_mutex);
        a_scene = m_scene;
        if (m_hasGains)
        {
            a_gains = m_scene ? m_scene->mixer.gains(m_gains) : m_gains;
            m_hasGains = false;
        }
        if (!m_requests.empty())
        {
            a_play = std::move(m_requests.front());
            m_requests.pop_front();
        }
    }

    /// @brief 旧デバイスを停止する前に新デバイスの生成と Bus 設定を済ませる
    void switch_output(std::unique_ptr<Output> &a_output)
    {
        std::unique_ptr<OutputRequest> request;
        std::array<float, k_busCount> gains{};
        {
            std::scoped_lock lock(m_mutex);
            request = std::move(m_pendingOutput);
            if (!request)
            {
                return;
            }
            gains = m_scene ? m_scene->mixer.gains(m_gains) : m_gains;
        }
        auto next = std::make_unique<Output>(m_wake.get());
        auto init = next->initialize(request->id.empty() ? nullptr : request->id.c_str());
        if (!init.has_value())
        {
            request->done.set_value(std::move(init));
            return;
        }
        auto applied = next->apply_gains(gains);
        if (applied.has_value())
        {
            a_output = std::move(next);
        }
        request->done.set_value(std::move(applied));
    }

    /// @brief Buffer 完了時と新規要求時だけ起き、フレーム進行とは独立して音声を補充する
    void process(std::unique_ptr<Output> &a_current, std::stop_token a_stop)
    {
        while (!a_stop.stop_requested())
        {
            switch_output(a_current);
            auto &output = *a_current;
            const auto status = output.callback.status.load(std::memory_order_acquire);
            if (FAILED(status))
            {
                diagnose(audio_error("Audio.OnCriticalError", status));
                break;
            }

            update_voices(output, a_stop);
            if (a_stop.stop_requested())
            {
                break;
            }
            std::optional<PlayRequest> play;
            std::optional<std::array<float, k_busCount>> gains;
            std::shared_ptr<const AudioScene> scene;
            take_requests(play, gains, scene);
            if (scene && output.scene != scene)
            {
                // Scene 音源は発音元 ID で、貸出に属する単発音は update_voices で停止する
                std::erase_if(output.voices, [&](const auto &a_playback)
                {
                    if (!a_playback->source)
                    {
                        return false;
                    }
                    const auto *source = find_source(*scene, *a_playback->source);
                    if (!source)
                    {
                        return true;
                    }
                    auto applied = output.apply_source(*a_playback, *scene, *source);
                    if (auto *error = applied.try_error())
                    {
                        diagnose_clip(*error, source->clipId);
                        return true;
                    }
                    return false;
                });
                output.scene = std::move(scene);
            }
            if (gains)
            {
                auto result = output.apply_gains(*gains);
                if (auto *error = result.try_error())
                {
                    diagnose(*error);
                }
            }
            if (play)
            {
                auto result = play_now(output, *play, a_stop);
                if (auto *error = result.try_error(); error && !a_stop.stop_requested())
                {
                    error->operation += play->location;
                    diagnose_clip(std::move(*error), play->clipId);
                }
                // 1 要求ごとに Stream の空きを確認し、短い音源を大量再生しても BGM の補充を続ける
                continue;
            }
            if (WaitForSingleObject(m_wake.get(), INFINITE) != WAIT_OBJECT_0)
            {
                diagnose(audio_error("Audio.WaitForSingleObject", HRESULT_FROM_WIN32(GetLastError())));
                break;
            }
        }
    }

    /// @brief デバイス作成とすべての Voice 呼び出しを一つの Thread で実行する
    void run(std::stop_token a_stop, std::promise<Result<void>> &a_ready)
    {
        bool initialized = false;
        try
        {
            const ComApartment com;
            if (FAILED(com.status))
            {
                a_ready.set_value(Result<void>::failure(audio_error("Audio.CoInitializeEx", com.status)));
                return;
            }
            auto output = std::make_unique<Output>(m_wake.get());
            auto init = output->initialize();
            initialized = init.has_value();
            m_isReady.store(initialized, std::memory_order_release);
            a_ready.set_value(std::move(init));
            if (initialized)
            {
                if (FAILED(output->spatialStatus))
                {
                    diagnose(audio_error("Audio.X3DAudioInitialize.fallback_2d", output->spatialStatus));
                }
                process(output, a_stop);
            }
            m_isReady.store(false, std::memory_order_release);
        }
        catch (...)
        {
            m_isReady.store(false, std::memory_order_release);
            if (!initialized)
            {
                a_ready.set_exception(std::current_exception());
            }
            else
            {
                diagnose({ErrorCategory::PlatformFailure, "Audio.worker.failure"});
            }
        }
        // 出力を失っても Session は存続する。処理を終えた音源と未処理の要求を先に返却する
        m_waves = {};
        std::scoped_lock lock(m_mutex);
        m_requests.clear();
        m_pendingOutput.reset();
    }

    eventOwner m_wake;
    std::unique_ptr<OutputRequest> m_pendingOutput;
    AudioClipLoader m_loader;
    AudioDiagnostic m_diagnostic;
    std::array<CachedWave, k_cachedWaves> m_waves;
    std::size_t m_nextWave = 0;
    std::mutex m_mutex;
    std::deque<PlayRequest> m_requests;
    std::shared_ptr<const AudioScene> m_scene;
    std::array<float, k_busCount> m_gains{1.0f, 1.0f, 1.0f};
    bool m_hasGains = false;
    std::atomic<bool> m_isReady{false};
    std::jthread m_thread;
};
} // namespace

/// @brief 実デバイスの喪失時と同じく、出力を開始せずに API の検証だけを利用する
std::unique_ptr<IAudioSystem> create_silent_audio_system()
{
    return std::make_unique<WindowsAudioSystem>(eventOwner{}, AudioClipLoader{}, AudioDiagnostic{});
}

Result<std::unique_ptr<IAudioSystem>> create_windows_audio_system(AudioClipLoader a_loader,
                                                                  AudioDiagnostic a_diagnostic)
{
    using CreateResult = Result<std::unique_ptr<IAudioSystem>>;
    if (!a_loader)
    {
        return CreateResult::failure({ErrorCategory::InvalidArgument, "Audio.create.loader"});
    }
    eventOwner wake(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!wake)
    {
        return CreateResult::failure(audio_error("Audio.CreateEvent", HRESULT_FROM_WIN32(GetLastError())));
    }
    try
    {
        auto audio =
            std::make_unique<WindowsAudioSystem>(std::move(wake), std::move(a_loader), std::move(a_diagnostic));
        auto result = audio->start();
        if (auto *error = result.try_error())
        {
            return CreateResult::failure(std::move(*error));
        }
        return CreateResult::success(std::move(audio));
    }
    catch (const std::exception &)
    {
        return CreateResult::failure({ErrorCategory::PlatformFailure, "Audio.create.exception"});
    }
}
} // namespace cue

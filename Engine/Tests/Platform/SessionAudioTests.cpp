#include <WindowsHost/SessionAudio.h>

#include <limits>

namespace
{
/// @brief 無音でも不正入力と機器の未接続を区別する
[[nodiscard]] bool rejects_argument(const cue::Result<void> &a_result)
{
    const auto *error = a_result.try_error();
    return error && error->category == cue::ErrorCategory::InvalidArgument;
}
} // namespace

/// @brief 出力のない Play と製品 App の共通経路で、音声要求が停止要因にならないことを確認する
int main()
{
    using cue::AudioBus;
    constexpr auto k_clip = "2753689a-ef75-4afb-9909-e12c89a75516";
    auto audio = cue::create_windows_session_audio(nullptr);
    if (!audio || audio->has_output())
    {
        return 1;
    }

    cue::AudioScene scene;
    auto &source = scene.emitters.emplace_back();
    source.clipId = k_clip;
    source.settings.isSpatial = true;
    if (!audio->submit_scene(scene).has_value())
    {
        return 5;
    }
    source.settings.maxDistance = source.settings.minDistance;
    if (!rejects_argument(audio->submit_scene(scene)))
    {
        return 6;
    }
    // デバイスも読み込み元もない状態で、通常の待機キュー容量を超えて要求を送る
    if (!audio->play(k_clip, AudioBus::Bgm, true).has_value() ||
        !audio->set_volume(AudioBus::Master, 0.5f).has_value())
    {
        return 2;
    }
    for (unsigned tick = 0; tick < 256; ++tick)
    {
        if (!audio->play(k_clip, AudioBus::Sfx, false, 0.5f).has_value() ||
            !audio->set_volume(AudioBus::Sfx, 0.75f).has_value())
        {
            return 3;
        }
    }
    if (audio->select_output({}).has_value() ||
        !rejects_argument(audio->select_output(std::string_view("A\0B", 3))) ||
        audio->has_output() || !rejects_argument(audio->play({}, AudioBus::Bgm)) ||
        !rejects_argument(audio->play(k_clip, AudioBus::Master)) ||
        !rejects_argument(audio->play(k_clip, AudioBus::Sfx, false, -1.0f)) ||
        !rejects_argument(audio->set_volume(static_cast<AudioBus>(99), 0.5f)) ||
        !rejects_argument(audio->set_volume(AudioBus::Sfx, std::numeric_limits<float>::quiet_NaN())))
    {
        return 4;
    }
    return 0;
}

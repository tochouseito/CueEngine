#include <Audio/WindowsAudioSystem.h>

#include <cmath>
#include <cstdio>

/// @brief 出力機器の有無に依存せず、実際の X3DAudio の左右・距離・向きと Mixer を確認する
int main()
{
    cue::AudioPose listener;
    cue::AudioEmitter emitter;
    emitter.settings.isSpatial = true;
    emitter.settings.minDistance = 1;
    emitter.settings.maxDistance = 5;
    emitter.pose.position = {1, 0, 0};
    auto near = cue::preview_windows_stereo(listener, emitter);
    emitter.pose.position = {3, 0, 0};
    auto far = cue::preview_windows_stereo(listener, emitter);
    listener.position = {4, 0, 0};
    auto left = cue::preview_windows_stereo(listener, emitter);
    listener.front = {0, 0, 1};
    auto turned = cue::preview_windows_stereo(listener, emitter);
    if (!near.has_value() || !far.has_value() || !left.has_value() || !turned.has_value())
    {
        return 1;
    }
    const auto right = *near.try_value();
    const auto distant = *far.try_value();
    const auto moved = *left.try_value();
    const auto reversed = *turned.try_value();
    std::printf("X3DAudio: near=(%.3f,%.3f) far=(%.3f,%.3f) moved=(%.3f,%.3f) rotated=(%.3f,%.3f)\n",
                right[0], right[1], distant[0], distant[1], moved[0], moved[1], reversed[0], reversed[1]);
    if (right[1] <= right[0] || std::abs(distant[1] - right[1] * 0.5f) > 0.0001f ||
        moved[0] <= moved[1] || reversed[1] <= reversed[0])
    {
        return 2;
    }
    emitter.pose.position = {9, 0, 0};
    auto silent = cue::preview_windows_stereo(listener, emitter);
    if (!silent.has_value() || *silent.try_value() != std::array<float, 2>{})
    {
        return 3;
    }
    emitter.pose.position = {4, 0, -1};
    emitter.settings.directivity = 1;
    auto behind = cue::preview_windows_stereo(listener, emitter);
    if (!behind.has_value() || *behind.try_value() != std::array<float, 2>{})
    {
        return 4;
    }
    cue::AudioMixerSettings mixer;
    mixer.sfxToBgm = true;
    mixer.gain = {0.5f, 0.5f, 0.5f};
    if (mixer.gains({1, 0.5f, 1}) != std::array<float, 3>{0.5f, 0.25f, 0.125f})
    {
        return 5;
    }
    mixer.muted[1] = true;
    if (mixer.gains({1, 1, 1}) != std::array<float, 3>{0.5f, 0, 0})
    {
        return 6;
    }
    mixer.bgmToSfx = true;
    return mixer.valid() ? 7 : 0;
}

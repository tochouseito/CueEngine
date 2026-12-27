#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace cue
{
/// @brief Master の音量を全体に適用し、Bgm と Sfx を個別に調整する
enum class AudioBus : std::uint32_t
{
    Master,
    Bgm,
    Sfx,
};

/// @brief 保存した音量と一時的なミュートを分ける。Bgm と Sfx は互いに同時には送らない
struct AudioMixerSettings final
{
    std::array<float, 3> gain{1.0f, 1.0f, 1.0f};
    std::array<bool, 3> muted{};
    bool bgmToSfx = false;
    bool sfxToBgm = false;

    /// @brief 負の値、非数、出力先の循環を保存前に拒否する
    [[nodiscard]] bool valid() const noexcept
    {
        for (float value : gain)
        {
            if (!(value >= 0.0f && value <= 1.0f))
            {
                return false;
            }
        }
        return !(bgmToSfx && sfxToBgm);
    }

    /// @brief グループに割り当てた親の音量を反映する。Master は最終出力で一度だけ掛ける
    [[nodiscard]] std::array<float, 3> gains(const std::array<float, 3> &a_controls) const noexcept
    {
        std::array<float, 3> values{};
        for (std::size_t i = 0; i < values.size(); ++i)
        {
            values[i] = muted[i] ? 0.0f : gain[i] * a_controls[i];
        }
        if (bgmToSfx)
        {
            values[1] *= values[2];
        }
        if (sfxToBgm)
        {
            values[2] *= values[1];
        }
        return values;
    }

    [[nodiscard]] bool operator==(const AudioMixerSettings &) const noexcept = default;
};

/// @brief 音源の位置・向きは Transform から取得する。音声未指定の Object も Listener にできる
struct AudioSourceSettings final
{
    AudioBus bus = AudioBus::Bgm;
    bool isSpatial = false;
    bool isListener = false;
    float minDistance = 1.0f;
    float maxDistance = 25.0f;
    float directivity = 0.0f;
    float rolloff = 1.0f;

    /// @brief 近距離での一定音量区間と減衰区間は重ならない
    [[nodiscard]] bool valid() const noexcept
    {
        return (bus == AudioBus::Bgm || bus == AudioBus::Sfx) && minDistance >= 0.0f && maxDistance > minDistance &&
               std::isfinite(maxDistance) && directivity >= 0.0f && directivity <= 1.0f && rolloff > 0.0f &&
               std::isfinite(rolloff);
    }

    [[nodiscard]] bool operator==(const AudioSourceSettings &) const noexcept = default;
};

/// @brief World と同じ右手系で Audio Thread へ渡す。Device 固有の座標変換は Backend が行う
struct AudioPose final
{
    std::array<float, 3> position{};
    std::array<float, 3> front{0.0f, 0.0f, -1.0f};
    std::array<float, 3> up{0.0f, 1.0f, 0.0f};
    [[nodiscard]] bool operator==(const AudioPose &) const noexcept = default;
};

/// @brief 同じ Scene 内の同一音源でも再生成後の Entity と旧 Voice を区別する
struct AudioSourceId final
{
    std::uint64_t world = 0;
    std::uint32_t index = 0;
    std::uint64_t generation = 0;
    std::uint64_t play = 0;
    [[nodiscard]] bool operator==(const AudioSourceId &) const noexcept = default;
};

/// @brief 同じ音源の位置更新では再生を巻き戻さず、ID が消えた場合だけ回収する
struct AudioEmitter final
{
    AudioSourceId id;
    std::string clipId;
    AudioSourceSettings settings;
    AudioPose pose;
    float gain = 1.0f;
    bool isLooping = true;
    [[nodiscard]] bool operator==(const AudioEmitter &) const noexcept = default;
};

/// @brief ECS の借用参照を音声スレッドへ持ち越さないよう、必要な値だけを保持する
struct AudioScene final
{
    AudioPose listener;
    AudioMixerSettings mixer;
    std::vector<AudioEmitter> emitters;
    [[nodiscard]] bool operator==(const AudioScene &) const noexcept = default;
};
} // namespace cue

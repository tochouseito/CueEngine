#pragma once

#include <cstdint>
#include <string>

#include <Audio/AudioScene.h>
#include <ECS/ECSManager.h>

namespace cue
{
/// @brief 音源の再生要求だけを所有する。音声出力と PCM の寿命は Backend が管理する
struct AudioSourceComponent final : ecs::IComponentTag
{
    std::string clipId;
    AudioSourceSettings settings;
    float gain = 1.0f;
    bool isPlaying = false;
    bool isLooping = true;
    std::uint64_t playGeneration = 0;
};
} // namespace cue

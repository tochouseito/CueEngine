#pragma once

#include <memory>

#include <Audio/AudioSystem.h>

namespace cue
{
class ResourceManager;

/// @brief Play と製品 App で同じ Windows Audio Backend を作る。デバイスを開けない場合は無音で続行する
/// ResourceManager は返された Audio が破棄されるまで借用する。未指定時も無音になり、has_output() で判別できる
[[nodiscard]] std::unique_ptr<IAudioSystem> create_windows_session_audio(ResourceManager *a_resources);
} // namespace cue

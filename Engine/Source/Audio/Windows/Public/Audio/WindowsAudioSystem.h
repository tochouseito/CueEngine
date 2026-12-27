#pragma once

#include <functional>
#include <memory>
#include <stop_token>
#include <string_view>

#include <Assets/AudioClip.h>
#include <Audio/AudioSystem.h>

namespace cue
{
/// @brief 実デバイスを開かず、点音源を左右のスピーカーへ分配する係数を値で返す
[[nodiscard]] Result<std::array<float, 2>> preview_windows_stereo(const AudioPose &a_listener,
                                                                  const AudioEmitter &a_source);

using AudioClipLoader = std::function<Result<AudioClip>(std::string_view, std::stop_token)>;
using AudioDiagnostic = std::function<void(const Error &)>;

/// @brief 既定の Windows 出力デバイスを開き、音声処理 Thread を起動する
///
/// Loader と診断 Callback は音声処理 Thread で呼ぶ。破棄が終わるまで参照先を保持する
/// Callback から音声出力を破棄しない。デバイス初期化に失敗した場合は Error を返す
[[nodiscard]] Result<std::unique_ptr<IAudioSystem>> create_windows_audio_system(AudioClipLoader a_loader,
                                                                                AudioDiagnostic a_diagnostic = {});

/// @brief デバイスも処理 Thread も使用せず、同じ引数検証を行う無音の出力を返す
[[nodiscard]] std::unique_ptr<IAudioSystem> create_silent_audio_system();
} // namespace cue

#pragma once

#include <cstdint>
#include <string_view>

#include <Audio/AudioScene.h>
#include <Foundation/Result.h>

namespace cue
{
/// @brief Runtime が所有する音声出力
///
/// API は複数 Thread から呼び出せる。破棄前に利用者の呼び出しを止める
class IAudioSystem
{
  public:
    /// @brief 再生を終了し、読み込み中のデータとデバイスを解放する
    virtual ~IAudioSystem() noexcept = default;

    /// @brief 有効な Scene 音源を値で通知する。消えた音源は停止し、単発の効果音は影響を受けない
    /// 引数は復帰まで借用する。待機枠が不足しても消えた音源は停止し、あふれた新規要求を報告する
    [[nodiscard]] virtual Result<void> submit_scene(const AudioScene &a_scene) = 0;

    /// @brief Asset ID で Bgm または Sfx の再生を要求する
    ///
    /// Asset ID をコピーし、読み込みとデコードは内部 Thread で処理する
    /// Result は要求の受付結果。受付後の音源やデバイスの失敗は診断出力に通知する
    [[nodiscard]] virtual Result<void> play(std::string_view a_clipId, AudioBus a_bus, bool a_isLooping = false,
                                            float a_gain = 1.0f) = 0;

    /// @brief 指定した Bus のゲインを 0 から 1 の範囲で変更する
    ///
    /// 次回の音声処理で再生中の音源にも反映する。値が無効な場合は従来のゲインを保持する
    [[nodiscard]] virtual Result<void> set_volume(AudioBus a_bus, float a_gain) = 0;

    /// @brief UTF-8 の出力先 ID に切り替える。空文字はシステムの既定出力
    /// 成功時は再生中の音を停止して音量を引き継ぐ。失敗時は従来の出力を保つ
    /// 切替完了まで待機するため、音声の Loader や診断 Callback からは呼ばない
    [[nodiscard]] virtual Result<void> select_output(std::string_view)
    {
        return Result<void>::failure({ErrorCategory::InvalidState, "Audio.output.unavailable"});
    }

    /// @brief 現在の出力可否を返す。出力を失った場合も有効な要求は無音で受け付ける
    /// 出力の切り替わりがない実装は、生成に成功した時点で利用できる
    [[nodiscard]] virtual bool has_output() const noexcept
    {
        return true;
    }
};
} // namespace cue

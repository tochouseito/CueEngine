#pragma once

#include <cstdint>
#include <stop_token>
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

    /// @brief 返却で停止できる単発音。停止後の要求と無音出力では何も再生しない
    [[nodiscard]] virtual Result<void> play_sfx(std::string_view a_clipId, float a_gain, std::stop_token a_owner)
    {
        if (a_owner.stop_requested() || !has_output())
        {
            return Result<void>::success();
        }
        if (a_owner.stop_possible())
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "Audio.play_sfx.owner_unsupported"});
        }
        return play(a_clipId, AudioBus::Sfx, false, a_gain);
    }

    /// @brief 個別に取り消せる再生を要求する。診断用の位置情報は受付中だけ借り、非同期再生時は複写する
    [[nodiscard]] virtual Result<void> play_owned(std::string_view a_clipId, AudioBus a_bus, bool a_loop,
                                                 float a_gain, std::stop_token a_owner, std::string_view)
    {
        if (a_bus == AudioBus::Sfx && !a_loop)
        {
            return play_sfx(a_clipId, a_gain, a_owner);
        }
        return Result<void>::failure({ErrorCategory::InvalidState, "Audio.play.owner_unsupported"});
    }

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

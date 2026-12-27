#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <vector>

#include <Foundation/Result.h>

namespace cue
{
// PCM は全量を読む。CookGameAssets.ps1 の同じ境界を取り込み・Pack・再生でも保証する
inline constexpr std::uint64_t k_maxWaveBytes = 16ull * 1024 * 1024;
inline constexpr std::uint64_t k_maxAudioStreamBytes = 1024ull * 1024 * 1024;

enum class AudioEncoding
{
    WavPcm,
    OggVorbis,
};

/// @brief 終了 0 は実尺に置き換える。空の区間や実尺を超える PCM Frame は許可しない
[[nodiscard]] constexpr bool is_valid_audio_loop(std::uint64_t a_start, std::uint64_t a_end,
                                                std::uint64_t a_frameCount) noexcept
{
    const auto end = a_end == 0 ? a_frameCount : a_end;
    return a_start < end && end <= a_frameCount;
}

/// @brief Audio Decoder が開いた音源の範囲を読み取るための所有値
/// read は指定範囲を全量取得し、範囲外または取消時は Error を返す
/// 位置は音源の先頭を基準とし、元 File や Pack の所有契約は作成元に従う
struct AudioClip final
{
    AudioEncoding encoding = AudioEncoding::WavPcm;
    std::uint64_t size = 0;
    // ループ位置はチャンネルをまとめた PCM Frame 単位。End の 0 は音源末尾を表す
    std::uint64_t loopStartFrame = 0;
    std::uint64_t loopEndFrame = 0;
    std::function<Result<std::vector<std::byte>>(std::uint64_t, std::size_t, std::stop_token)> read;
};
} // namespace cue

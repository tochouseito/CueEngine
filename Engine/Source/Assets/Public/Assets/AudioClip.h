#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <stop_token>
#include <vector>

#include <Foundation/Result.h>

namespace cue
{
enum class AudioEncoding
{
    WavPcm,
    OggVorbis,
};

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

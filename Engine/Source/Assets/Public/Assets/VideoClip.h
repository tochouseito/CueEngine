#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <Foundation/Result.h>

namespace cue
{
/// @brief 映像は上から下の BGR24、音声はチャンネル交互の Little Endian PCM16
struct VideoFormat final
{
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t fps;
    std::uint32_t frameCount;
    std::uint32_t sampleRate;
    std::uint32_t channels;
};

/// @brief ヘッダと映像・音声の長さを検証した短尺 Clip。複数の再生位置で共有できる
class VideoClip final
{
  public:
    /// @brief 表示用 Texture と音声出力を初期化するための形式を返す
    [[nodiscard]] VideoFormat format() const noexcept;

  private:
    friend class AssetPack;
    friend class VideoPlayback;
    VideoClip(VideoFormat a_format, std::vector<std::byte> a_bytes);

    VideoFormat m_format;
    std::vector<std::byte> m_bytes;
};

enum class VideoStatus
{
    Stopped,
    Playing,
    Ended,
};

/// @brief 単一 Thread 上で音声先読みと表示を分離する。出力先は呼出元が所有する
class VideoPlayback final
{
  public:
    /// @brief 新しい Clip の先頭から再生する。出力機器の再生済み PCM フレーム数も 0 に戻す
    [[nodiscard]] Result<void> start(std::shared_ptr<const VideoClip> a_clip);
    /// @brief 途中でも Clip の参照を解放する。音声機器に提出済みのバッファは呼出側で停止する
    void stop() noexcept;
    [[nodiscard]] VideoStatus status() const noexcept;

    /// @brief 音声機器へ次に提出する PCM16 を取得する。戻り値は全チャンネルをまとめたフレーム数
    [[nodiscard]] Result<std::size_t> read_audio(std::span<std::int16_t> a_samples);

    /// @brief 音声機器が再生済みの PCM フレーム数から表示位置を決定し、RGBA8 に展開する
    /// 遅れた映像は飛ばす。同一フレームと末尾では出力せず空の番号を返す
    [[nodiscard]] Result<std::optional<std::uint32_t>> present(std::uint64_t a_played,
                                                               std::span<std::byte> a_rgba);

  private:
    std::shared_ptr<const VideoClip> m_clip;
    VideoStatus m_status = VideoStatus::Stopped;
    std::uint64_t m_submitted = 0;
    std::uint64_t m_played = 0;
    std::optional<std::uint32_t> m_frame;
};
} // namespace cue

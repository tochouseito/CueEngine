#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

#include <Assets/AudioClip.h>

namespace cue::audio
{
/// @brief 出力先に依存しない PCM の形式。1 Frame は全チャンネルの 1 サンプルずつを含む
struct PcmFormat final
{
    std::uint32_t channels;
    std::uint32_t sampleRate;
    std::uint32_t bitsPerSample;

    /// @brief 検証済みの PCM で 1 Frame を占める Byte 数を返す
    [[nodiscard]] constexpr std::uint32_t frame_bytes() const noexcept
    {
        return channels * bitsPerSample / 8;
    }
};

struct LoopRange final
{
    std::uint64_t begin;
    std::uint64_t end;
};

struct WaveData final
{
    PcmFormat format;
    std::vector<std::byte> file;
    std::size_t sampleOffset;
    std::size_t sampleSize;
    LoopRange loop;
};

/// @brief 短い PCM WAV を検証し、デバイスに渡す PCM 領域を確定する
[[nodiscard]] Result<WaveData> decode_wave(const AudioClip &a_clip, std::stop_token a_stop);

/// @brief 編集と Cook で再生時と同じ PCM 実尺を取得する。既存の範囲が不正でも修正できるよう無視する
/// 同期的に読込む。WAV は上限内で全読込し、Vorbis は圧縮データを範囲読込みする
[[nodiscard]] Result<std::uint64_t> frame_count(AudioClip a_clip);

/// @brief AudioClip の範囲読み込みから Ogg Vorbis を順次デコードする
class VorbisStream final
{
    struct ConstructionToken
    {
    };

  public:
    /// @brief 呼び出し元が持つ Stop Token で取得を中断できるストリームを開く
    [[nodiscard]] static Result<std::unique_ptr<VorbisStream>> open(AudioClip a_clip, bool a_isLooping,
                                                                    std::stop_token a_stop);

    /// @brief Factory がデコーダーを開くまで、Callback の参照先になる読み込み状態を保持する
    VorbisStream(ConstructionToken, AudioClip a_clip, bool a_isLooping, std::stop_token a_stop);

    /// @brief デコーダーを閉じ、ファイルまたは AssetPack の保持を終える
    ~VorbisStream();

    /// @brief 再生開始から終了まで固定の PCM Format を返す
    [[nodiscard]] const PcmFormat &format() const noexcept;

    /// @brief PCM を Buffer にデコードし、ループの境界をサンプル単位で折り返す
    [[nodiscard]] Result<std::size_t> read(std::span<std::uint8_t> a_output);

    /// @brief ループなしで有効なサンプルをすべて読み終えたか返す
    [[nodiscard]] bool has_ended() const noexcept;

  private:
    friend Result<std::uint64_t> frame_count(AudioClip a_clip);
    struct Decoder;

    /// @brief libvorbisfile の fread 契約に従い完全に読み取れた要素数を返す
    static std::size_t read_callback(void *a_output, std::size_t a_size, std::size_t a_count, void *a_context) noexcept;

    /// @brief Owner が持つ音源の範囲を検証し、Byte 位置を変更する
    static int seek_callback(void *a_context, std::int64_t a_offset, int a_origin) noexcept;

    /// @brief libvorbisfile に圧縮データの次の Byte 位置を返す
    static long tell_callback(void *a_context) noexcept;

    /// @brief 圧縮データの範囲をコピーし、細かい連続読み込みを 1 回の I/O にまとめる
    std::size_t read_encoded(void *a_output, std::size_t a_size, std::size_t a_count);

    /// @brief 失敗した I/O を優先し、なければデコーダーの診断を付ける
    [[nodiscard]] Error decode_error(const char *a_operation, long a_code) const;

    AudioClip m_clip;
    std::stop_token m_stop;
    std::vector<std::byte> m_encoded;
    std::uint64_t m_encodedStart = 0;
    std::uint64_t m_position = 0;
    std::optional<Error> m_ioError;
    bool m_hasReadException = false;

    std::unique_ptr<Decoder> m_decoder;
    PcmFormat m_format{};
    LoopRange m_loop{};
    std::uint64_t m_frame = 0;
    bool m_isOpen = false;
    bool m_isLooping = false;
};
} // namespace cue::audio

#include <Assets/AudioDecode.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

#include <vorbis/vorbisfile.h>

namespace cue::audio
{
struct VorbisStream::Decoder final
{
    OggVorbis_File file{};
};

namespace
{
constexpr std::size_t k_encodedReadBytes = 64 * 1024;
constexpr std::uint16_t k_waveFormatPcm = 1;
constexpr std::uint16_t k_waveFormatExtensible = 0xfffe;
// WAVE_FORMAT_EXTENSIBLE の SubFormat に書かれる KSDATAFORMAT_SUBTYPE_PCM の Little Endian 表現
constexpr std::array<std::uint8_t, 16> k_pcmSubFormat{1, 0, 0, 0, 0, 0, 16, 0, 128, 0, 0, 170, 0, 56, 155, 113};

/// @brief WAV に保存された Little Endian 整数をアラインメントに依存せず読み出す
[[nodiscard]] std::uint32_t read_uint(std::span<const std::byte> a_bytes)
{
    std::uint32_t value = 0;
    for (std::size_t index = 0; index < a_bytes.size(); ++index)
    {
        value |= std::to_integer<std::uint32_t>(a_bytes[index]) << (8 * index);
    }
    return value;
}

/// @brief RIFF の Chunk ID を 4 Byte で比較する
[[nodiscard]] bool has_id(std::span<const std::byte> a_bytes, const char (&a_id)[5])
{
    return std::memcmp(a_bytes.data(), a_id, 4) == 0;
}

/// @brief 標準 PCM と、サンプル幅が一致する Extensible PCM を同じレイアウトとして扱う
[[nodiscard]] bool is_pcm_format(std::span<const std::byte> a_format)
{
    if (a_format.size() < 16)
    {
        return false;
    }
    const auto tag = read_uint(a_format.first(2));
    if (tag == k_waveFormatPcm)
    {
        return true;
    }
    return tag == k_waveFormatExtensible && a_format.size() >= 40 && read_uint(a_format.subspan(16, 2)) >= 22 &&
           read_uint(a_format.subspan(18, 2)) == read_uint(a_format.subspan(14, 2)) &&
           std::memcmp(a_format.data() + 24, k_pcmSubFormat.data(), k_pcmSubFormat.size()) == 0;
}

/// @brief フレーム範囲の末尾 0 を解決し、空の範囲と PCM の末尾超過を防ぐ
[[nodiscard]] Result<LoopRange> resolve_loop(const AudioClip &a_clip, std::uint64_t a_frameCount)
{
    const auto begin = a_clip.loopStartFrame;
    const auto end = a_clip.loopEndFrame != 0 ? a_clip.loopEndFrame : a_frameCount;
    if (!is_valid_audio_loop(begin, a_clip.loopEndFrame, a_frameCount))
    {
        return Result<LoopRange>::failure({ErrorCategory::InvalidArgument, "Audio.clip.loop_range"});
    }
    return Result<LoopRange>::success({begin, end});
}

/// @brief 対応する PCM 形式を検査する。周波数の範囲は XAudio2 の Source Voice と揃える
[[nodiscard]] bool is_supported_format(std::uint32_t a_channels, std::uint32_t a_sampleRate,
                                       std::uint32_t a_bitsPerSample)
{
    return a_channels >= 1 && a_channels <= 2 && a_sampleRate >= 1000 && a_sampleRate <= 200000 &&
           (a_bitsPerSample == 8 || a_bitsPerSample == 16 || a_bitsPerSample == 24 || a_bitsPerSample == 32);
}
} // namespace

Result<WaveData> decode_wave(const AudioClip &a_clip, std::stop_token a_stop)
{
    if (a_clip.size < 12 || a_clip.size > k_maxWaveBytes || !a_clip.read)
    {
        return Result<WaveData>::failure({ErrorCategory::InvalidArgument, "Audio.wave.size"});
    }
    auto result = a_clip.read(0, static_cast<std::size_t>(a_clip.size), a_stop);
    if (auto *error = result.try_error())
    {
        return Result<WaveData>::failure(std::move(*error));
    }
    auto file = result.take_value();
    const std::span<const std::byte> bytes(file);
    if (bytes.size() != a_clip.size || !has_id(bytes, "RIFF") || !has_id(bytes.subspan(8), "WAVE"))
    {
        return Result<WaveData>::failure({ErrorCategory::InvalidArgument, "Audio.wave.riff"});
    }
    const auto riffSize = read_uint(bytes.subspan(4, 4));
    if (riffSize < 4 || riffSize > bytes.size() - 8)
    {
        return Result<WaveData>::failure({ErrorCategory::InvalidArgument, "Audio.wave.riff_size"});
    }

    // RIFF にはメタデータも含まれるため、Chunk の ID と Word 境界を使って PCM を探す
    std::span<const std::byte> format;
    std::span<const std::byte> samples;
    const std::size_t riffEnd = 8 + riffSize;
    for (std::size_t chunk = 12; chunk < riffEnd;)
    {
        if (riffEnd - chunk < 8)
        {
            return Result<WaveData>::failure({ErrorCategory::InvalidArgument, "Audio.wave.chunk_header"});
        }
        const auto header = bytes.subspan(chunk, 8);
        const auto chunkSize = static_cast<std::size_t>(read_uint(header.subspan(4)));
        const auto padding = chunkSize % 2;
        chunk += 8;
        if (chunkSize + padding > riffEnd - chunk)
        {
            return Result<WaveData>::failure({ErrorCategory::InvalidArgument, "Audio.wave.chunk_size"});
        }
        if (format.empty() && has_id(header, "fmt "))
        {
            format = bytes.subspan(chunk, chunkSize);
        }
        if (samples.empty() && has_id(header, "data"))
        {
            samples = bytes.subspan(chunk, chunkSize);
        }
        chunk += chunkSize + padding;
    }

    if (!is_pcm_format(format) || samples.empty())
    {
        return Result<WaveData>::failure({ErrorCategory::InvalidArgument, "Audio.wave.pcm"});
    }
    const auto channels = read_uint(format.subspan(2, 2));
    const auto sampleRate = read_uint(format.subspan(4, 4));
    const auto bits = read_uint(format.subspan(14, 2));
    if (!is_supported_format(channels, sampleRate, bits))
    {
        return Result<WaveData>::failure({ErrorCategory::InvalidArgument, "Audio.wave.format"});
    }
    const PcmFormat pcm{channels, sampleRate, bits};
    if (read_uint(format.subspan(12, 2)) != pcm.frame_bytes() ||
        read_uint(format.subspan(8, 4)) != sampleRate * pcm.frame_bytes() || samples.size() % pcm.frame_bytes() != 0)
    {
        return Result<WaveData>::failure({ErrorCategory::InvalidArgument, "Audio.wave.block_alignment"});
    }
    auto loop = resolve_loop(a_clip, samples.size() / pcm.frame_bytes());
    if (auto *error = loop.try_error())
    {
        return Result<WaveData>::failure(std::move(*error));
    }
    const auto sampleOffset = static_cast<std::size_t>(samples.data() - bytes.data());
    return Result<WaveData>::success({pcm, std::move(file), sampleOffset, samples.size(), loop.take_value()});
}

Result<std::uint64_t> frame_count(AudioClip a_clip)
{
    using countResult = Result<std::uint64_t>;
    a_clip.loopStartFrame = 0;
    a_clip.loopEndFrame = 0;
    try
    {
        if (a_clip.encoding == AudioEncoding::WavPcm)
        {
            const auto wave = decode_wave(a_clip, {});
            return wave.has_value() ? countResult::success(wave.try_value()->loop.end)
                                    : countResult::failure(*wave.try_error());
        }
        const auto stream = VorbisStream::open(std::move(a_clip), false, {});
        return stream.has_value() ? countResult::success((*stream.try_value())->m_loop.end)
                                  : countResult::failure(*stream.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return countResult::failure({ErrorCategory::PlatformFailure, "Audio.clip.allocation"});
    }
}

VorbisStream::VorbisStream(ConstructionToken, AudioClip a_clip, bool a_isLooping, std::stop_token a_stop)
    : m_clip(std::move(a_clip)), m_stop(a_stop), m_decoder(std::make_unique<Decoder>()), m_isLooping(a_isLooping)
{
}

VorbisStream::~VorbisStream()
{
    // Open に成功した場合だけ libvorbisfile が内部領域を所有する
    if (m_isOpen)
    {
        ov_clear(&m_decoder->file);
    }
}

Result<std::unique_ptr<VorbisStream>> VorbisStream::open(AudioClip a_clip, bool a_isLooping, std::stop_token a_stop)
{
    using OpenResult = Result<std::unique_ptr<VorbisStream>>;
    if (a_stop.stop_requested())
    {
        return OpenResult::failure({ErrorCategory::InvalidState, "Audio.vorbis.cancelled"});
    }
    // Windows の tell_func は signed long を返すため、音源内の全 Byte 位置を表せることを確認する
    if (a_clip.size == 0 || a_clip.size > static_cast<std::uint64_t>(std::numeric_limits<long>::max()) || !a_clip.read)
    {
        return OpenResult::failure({ErrorCategory::InvalidArgument, "Audio.vorbis.size"});
    }
    auto stream = std::make_unique<VorbisStream>(ConstructionToken{}, std::move(a_clip), a_isLooping, a_stop);
    const ov_callbacks callbacks{read_callback, seek_callback, nullptr, tell_callback};
    const int error = ov_open_callbacks(stream.get(), &stream->m_decoder->file, nullptr, 0, callbacks);
    if (error != 0)
    {
        return OpenResult::failure(stream->decode_error("Audio.vorbis.open", error));
    }
    stream->m_isOpen = true;
    if (stream->m_ioError || stream->m_hasReadException)
    {
        return OpenResult::failure(stream->decode_error("Audio.vorbis.open", 0));
    }

    // 途中で音声 Format が変わらないよう、1 本の論理ストリームを持つファイルに限定する
    const auto links = ov_streams(&stream->m_decoder->file);
    const auto *info = ov_info(&stream->m_decoder->file, 0);
    const auto frames = ov_pcm_total(&stream->m_decoder->file, 0);
    if (links != 1 || !info || frames <= 0 ||
        !is_supported_format(static_cast<std::uint32_t>(info->channels), static_cast<std::uint32_t>(info->rate), 16))
    {
        return OpenResult::failure({ErrorCategory::InvalidArgument, "Audio.vorbis.format"});
    }
    stream->m_format = {static_cast<std::uint32_t>(info->channels), static_cast<std::uint32_t>(info->rate), 16};
    auto loop = resolve_loop(stream->m_clip, static_cast<std::uint64_t>(frames));
    if (auto *failure = loop.try_error())
    {
        return OpenResult::failure(std::move(*failure));
    }
    stream->m_loop = a_isLooping ? loop.take_value() : LoopRange{0, static_cast<std::uint64_t>(frames)};
    return OpenResult::success(std::move(stream));
}

const PcmFormat &VorbisStream::format() const noexcept
{
    return m_format;
}

bool VorbisStream::has_ended() const noexcept
{
    return !m_isLooping && m_frame == m_loop.end;
}

Result<std::size_t> VorbisStream::read(std::span<std::uint8_t> a_output)
{
    using ReadResult = Result<std::size_t>;
    std::size_t written = 0;
    std::optional<std::size_t> loopOffset;
    const auto block = m_format.frame_bytes();
    while (a_output.size() - written >= block && !has_ended())
    {
        if (m_stop.stop_requested())
        {
            return ReadResult::failure({ErrorCategory::InvalidState, "Audio.vorbis.cancelled"});
        }
        if (m_frame == m_loop.end)
        {
            if (loopOffset)
            {
                // 1 Buffer に収まるループは PCM を繰り返し使い、短い周期で Seek が連続するのを避ける
                const auto loopBytes = written - *loopOffset;
                while (loopBytes <= a_output.size() - written)
                {
                    std::memcpy(a_output.data() + written, a_output.data() + *loopOffset, loopBytes);
                    written += loopBytes;
                }
                if (a_output.size() - written < block)
                {
                    break;
                }
            }
            const int error = ov_pcm_seek(&m_decoder->file, static_cast<ogg_int64_t>(m_loop.begin));
            if (error != 0 || m_ioError || m_hasReadException)
            {
                return ReadResult::failure(decode_error("Audio.vorbis.seek", error));
            }
            m_frame = m_loop.begin;
            loopOffset = written;
        }

        const auto capacityFrames = std::min<std::uint64_t>(
            (a_output.size() - written) / block, static_cast<std::uint64_t>(std::numeric_limits<int>::max()) / block);
        const auto requested = static_cast<int>(std::min(capacityFrames, m_loop.end - m_frame) * block);
        int link = 0;
        const auto decoded =
            ov_read(&m_decoder->file, reinterpret_cast<char *>(a_output.data() + written), requested, 0, 2, 1, &link);
        if (decoded <= 0 || decoded % block != 0 || m_ioError || m_hasReadException)
        {
            return ReadResult::failure(decode_error("Audio.vorbis.decode", decoded));
        }
        written += static_cast<std::size_t>(decoded);
        m_frame += static_cast<std::uint64_t>(decoded / block);
    }
    return ReadResult::success(written);
}

std::size_t VorbisStream::read_callback(void *a_output, std::size_t a_size, std::size_t a_count,
                                        void *a_context) noexcept
{
    auto &stream = *static_cast<VorbisStream *>(a_context);
    std::size_t itemsRead = 0;
    try
    {
        itemsRead = stream.read_encoded(a_output, a_size, a_count);
    }
    catch (...)
    {
        // C Library の Callback から C++ Exception を越境させず、Read 失敗を呼出側に返す
        stream.m_hasReadException = true;
    }
    // libvorbisfile は正常な EOF と読込失敗を errno で区別する。EOF 扱いで末尾ページの探索を繰り返させない
    if (itemsRead == 0 && (stream.m_ioError || stream.m_hasReadException))
    {
        errno = EIO;
    }
    return itemsRead;
}

int VorbisStream::seek_callback(void *a_context, std::int64_t a_offset, int a_origin) noexcept
{
    auto &stream = *static_cast<VorbisStream *>(a_context);
    ogg_int64_t base = 0;
    switch (a_origin)
    {
    case SEEK_SET:
        break;
    case SEEK_CUR:
        base = static_cast<ogg_int64_t>(stream.m_position);
        break;
    case SEEK_END:
        base = static_cast<ogg_int64_t>(stream.m_clip.size);
        break;
    default:
        return -1;
    }
    if (a_offset < -base || a_offset > static_cast<ogg_int64_t>(stream.m_clip.size) - base)
    {
        return -1;
    }
    stream.m_position = static_cast<std::uint64_t>(base + a_offset);
    return 0;
}

long VorbisStream::tell_callback(void *a_context) noexcept
{
    return static_cast<long>(static_cast<const VorbisStream *>(a_context)->m_position);
}

std::size_t VorbisStream::read_encoded(void *a_output, std::size_t a_size, std::size_t a_count)
{
    if (a_size == 0 || a_count == 0 || m_ioError || m_hasReadException)
    {
        return 0;
    }
    const auto itemCount = std::min<std::uint64_t>(a_count, (m_clip.size - m_position) / a_size);
    const auto byteCount = static_cast<std::size_t>(itemCount) * a_size;
    auto *output = static_cast<std::byte *>(a_output);
    std::size_t copied = 0;
    while (copied < byteCount)
    {
        if (m_stop.stop_requested())
        {
            m_ioError = Error{ErrorCategory::InvalidState, "Audio.vorbis.cancelled"};
            break;
        }
        if (m_position < m_encodedStart || m_position - m_encodedStart >= m_encoded.size())
        {
            const auto length =
                static_cast<std::size_t>(std::min<std::uint64_t>(k_encodedReadBytes, m_clip.size - m_position));
            auto result = m_clip.read(m_position, length, m_stop);
            if (auto *error = result.try_error())
            {
                m_ioError = std::move(*error);
                break;
            }
            if (result.try_value()->size() != length)
            {
                m_ioError = Error{ErrorCategory::InvalidState, "Audio.vorbis.short_read"};
                break;
            }
            m_encoded = result.take_value();
            m_encodedStart = m_position;
        }
        const auto offset = static_cast<std::size_t>(m_position - m_encodedStart);
        const auto count = std::min(byteCount - copied, m_encoded.size() - offset);
        std::memcpy(output + copied, m_encoded.data() + offset, count);
        copied += count;
        m_position += count;
    }
    return copied / a_size;
}

Error VorbisStream::decode_error(const char *a_operation, long a_code) const
{
    if (m_ioError)
    {
        return *m_ioError;
    }
    const auto category = m_hasReadException ? ErrorCategory::PlatformFailure : ErrorCategory::InvalidArgument;
    return {category, a_operation, a_code};
}
} // namespace cue::audio

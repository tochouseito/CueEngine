#include <Assets/VideoClip.h>

#include <algorithm>
#include <bit>
#include <utility>

namespace cue
{
VideoClip::VideoClip(VideoFormat a_format, std::vector<std::byte> a_bytes)
    : m_format(a_format), m_bytes(std::move(a_bytes))
{
}

VideoFormat VideoClip::format() const noexcept
{
    return m_format;
}

Result<void> VideoPlayback::start(std::shared_ptr<const VideoClip> a_clip)
{
    if (!a_clip)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "VideoPlayback.missing_clip"});
    }
    stop();
    m_clip = std::move(a_clip);
    m_status = VideoStatus::Playing;
    return Result<void>::success();
}

void VideoPlayback::stop() noexcept
{
    m_clip.reset();
    m_status = VideoStatus::Stopped;
    m_submitted = m_played = 0;
    m_frame.reset();
}

VideoStatus VideoPlayback::status() const noexcept
{
    return m_status;
}

Result<std::size_t> VideoPlayback::read_audio(std::span<std::int16_t> a_samples)
{
    using audioResult = Result<std::size_t>;
    if (!m_clip)
    {
        return audioResult::failure({ErrorCategory::InvalidState, "VideoPlayback.stopped"});
    }
    const auto format = m_clip->format();
    if (a_samples.size() % format.channels != 0)
    {
        return audioResult::failure({ErrorCategory::InvalidArgument, "VideoPlayback.channels"});
    }
    const std::size_t start = static_cast<std::size_t>(format.width) * format.height * 3 * format.frameCount;
    const auto pcm = std::span<const std::byte>(m_clip->m_bytes).subspan(start + m_submitted * format.channels * 2);
    const auto count = (std::min)(a_samples.size(), pcm.size() / 2);
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto sample = std::to_integer<unsigned>(pcm[i * 2]) | (std::to_integer<unsigned>(pcm[i * 2 + 1]) << 8);
        a_samples[i] = std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(sample));
    }
    m_submitted += count / format.channels;
    return audioResult::success(count / format.channels);
}

Result<std::optional<std::uint32_t>> VideoPlayback::present(std::uint64_t a_played, std::span<std::byte> a_rgba)
{
    using frameResult = Result<std::optional<std::uint32_t>>;
    if (!m_clip)
    {
        return frameResult::failure({ErrorCategory::InvalidState, "VideoPlayback.stopped"});
    }
    if (a_played > m_submitted || a_played < m_played)
    {
        return frameResult::failure({ErrorCategory::InvalidArgument, "VideoPlayback.audio_clock"});
    }
    const auto format = m_clip->format();
    const auto frame = static_cast<std::uint32_t>(a_played / (format.sampleRate / format.fps));
    if (frame == format.frameCount)
    {
        stop();
        m_status = VideoStatus::Ended;
        return frameResult::success({});
    }
    const std::size_t pixels = format.width * format.height;
    if (a_rgba.size() != pixels * 4)
    {
        return frameResult::failure({ErrorCategory::InvalidArgument, "VideoPlayback.output_size"});
    }
    m_played = a_played;
    if (frame == m_frame)
    {
        return frameResult::success({});
    }
    const auto input = std::span<const std::byte>(m_clip->m_bytes).subspan(pixels * frame * 3, pixels * 3);
    for (std::size_t i = 0; i < pixels; ++i)
    {
        a_rgba[i * 4] = input[i * 3 + 2];
        a_rgba[i * 4 + 1] = input[i * 3 + 1];
        a_rgba[i * 4 + 2] = input[i * 3];
        a_rgba[i * 4 + 3] = std::byte{255};
    }
    m_frame = frame;
    return frameResult::success(frame);
}
} // namespace cue

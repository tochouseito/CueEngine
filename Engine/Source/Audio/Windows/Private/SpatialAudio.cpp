#include "SpatialAudio.h"

#include <algorithm>
#include <bit>
#include <cmath>

#include <Audio/WindowsAudioSystem.h>

namespace cue::audio
{
namespace
{
/// @brief X3DAudio の左手系に合わせて Z を反転する
[[nodiscard]] X3DAUDIO_VECTOR to_left_handed(const std::array<float, 3> &a_value) noexcept
{
    return {a_value[0], a_value[1], -a_value[2]};
}

/// @brief 回転から計算した軸であることを確認し、壊れた姿勢のまま SDK に渡さない
[[nodiscard]] bool valid_pose(const AudioPose &a_pose) noexcept
{
    float front = 0.0f;
    float up = 0.0f;
    float dot = 0.0f;
    for (std::size_t i = 0; i < 3; ++i)
    {
        if (!std::isfinite(a_pose.position[i]))
        {
            return false;
        }
        front += a_pose.front[i] * a_pose.front[i];
        up += a_pose.up[i] * a_pose.up[i];
        dot += a_pose.front[i] * a_pose.up[i];
    }
    constexpr float k_tolerance = 0.0001f;
    return std::abs(front - 1.0f) < k_tolerance && std::abs(up - 1.0f) < k_tolerance && std::abs(dot) < k_tolerance;
}
} // namespace

HRESULT SpatialAudio::initialize(DWORD a_mask, std::uint32_t a_channels) noexcept
{
    m_channels = 0;
    if (a_channels == 0 || static_cast<std::uint32_t>(std::popcount(a_mask)) != a_channels)
    {
        return E_INVALIDARG;
    }
    const auto status = X3DAudioInitialize(a_mask, X3DAUDIO_SPEED_OF_SOUND, m_instance);
    if (SUCCEEDED(status))
    {
        m_channels = a_channels;
    }
    return status;
}

bool SpatialAudio::calculate(const AudioPose &a_listener, const AudioEmitter &a_source,
                             std::span<float> a_matrix) const noexcept
{
    const auto &settings = a_source.settings;
    if (m_channels == 0 || m_channels != a_matrix.size() || !settings.valid() ||
        !valid_pose(a_listener) || !valid_pose(a_source.pose))
    {
        return false;
    }
    float dot = 0.0f;
    float lengthSquared = 0.0f;
    for (std::size_t i = 0; i < 3; ++i)
    {
        const float delta = a_listener.position[i] - a_source.pose.position[i];
        dot += delta * a_source.pose.front[i];
        lengthSquared += delta * delta;
    }
    // 遠方で停止するとループの再生位置が飛ぶため、Voice を維持したまま音量だけを落とす
    const float distance = std::sqrt(lengthSquared);
    if (distance >= settings.maxDistance)
    {
        std::ranges::fill(a_matrix, 0.0f);
        return true;
    }
    const float t = (std::max)(distance - settings.minDistance, 0.0f) / (settings.maxDistance - settings.minDistance);
    const float cosine = distance > 0.0f ? std::clamp(dot / distance, -1.0f, 1.0f) : 1.0f;
    const float gain = std::pow(1.0f - t, settings.rolloff) * (1.0f - 0.5f * settings.directivity * (1.0f - cosine));

    X3DAUDIO_LISTENER listener{};
    listener.Position = to_left_handed(a_listener.position);
    listener.OrientFront = to_left_handed(a_listener.front);
    listener.OrientTop = to_left_handed(a_listener.up);
    // 方向の分配だけを X3DAudio に委ねる。距離減衰を二重に掛けない
    X3DAUDIO_DISTANCE_CURVE_POINT points[] = {{0.0f, 1.0f}, {1.0f, 1.0f}};
    X3DAUDIO_DISTANCE_CURVE curve{points, 2};
    X3DAUDIO_EMITTER emitter{};
    emitter.Position = to_left_handed(a_source.pose.position);
    emitter.OrientFront = to_left_handed(a_source.pose.front);
    emitter.OrientTop = to_left_handed(a_source.pose.up);
    emitter.ChannelCount = 1;
    emitter.CurveDistanceScaler = 1.0f;
    emitter.pVolumeCurve = &curve;
    X3DAUDIO_DSP_SETTINGS dsp{};
    dsp.SrcChannelCount = 1;
    dsp.DstChannelCount = m_channels;
    dsp.pMatrixCoefficients = a_matrix.data();
    X3DAudioCalculate(m_instance, &listener, &emitter, X3DAUDIO_CALCULATE_MATRIX, &dsp);
    for (auto &channel : a_matrix)
    {
        channel *= gain;
    }
    return true;
}
} // namespace cue::audio

namespace cue
{
Result<std::array<float, 2>> preview_windows_stereo(const AudioPose &a_listener, const AudioEmitter &a_source)
{
    audio::SpatialAudio spatial;
    std::array<float, 2> matrix{};
    using previewResult = Result<std::array<float, 2>>;
    if (FAILED(spatial.initialize(SPEAKER_STEREO, 2)) || !spatial.calculate(a_listener, a_source, matrix))
    {
        return previewResult::failure({ErrorCategory::InvalidArgument, "Audio.stereo"});
    }
    return previewResult::success(matrix);
}
} // namespace cue

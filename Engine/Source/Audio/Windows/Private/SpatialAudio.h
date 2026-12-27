#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <Windows.h>
#include <x3daudio.h>

#include <Audio/AudioScene.h>

namespace cue::audio
{
/// @brief 出力デバイスごとの X3DAudio 設定。Backend の Audio Thread だけが所有する
class SpatialAudio final
{
  public:
    /// @brief Master のチャンネル配置が確定した時点で初期化する
    [[nodiscard]] HRESULT initialize(DWORD a_mask, std::uint32_t a_channels) noexcept;
    /// @brief 右手系で渡された姿勢から、出力チャンネル数ぶんの係数を自前の配列に書き込む
    [[nodiscard]] bool calculate(const AudioPose &a_listener, const AudioEmitter &a_source,
                                 std::span<float> a_matrix) const noexcept;
    [[nodiscard]] std::uint32_t channels() const noexcept { return m_channels; }

  private:
    X3DAUDIO_HANDLE m_instance{};
    std::uint32_t m_channels = 0;
};
} // namespace cue::audio

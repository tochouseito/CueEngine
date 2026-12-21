#pragma once

#include <optional>

#include <Foundation/Hardware.h>

namespace cue
{
/// @brief Host 単位の対応状態。所有 Thread だけが更新し、他の利用者には snapshot の値を渡す
class HardwareManager final
{
  public:
    /// @brief 機器の共通状態を複製し、表示経路や Session 固有の制約を個別に解決する
    explicit constexpr HardwareManager(HardwareSnapshot a_initial = {}) noexcept : m_current(a_initial) {}

    /// @brief 機器照会の失敗と非対応を区別し、利用条件を満たす場合だけ要求を実効値にする
    constexpr void resolve(HardwareFeature a_feature, std::optional<bool> a_support, bool a_requested,
                           HardwareReason a_constraint = HardwareReason::None) noexcept
    {
        const auto index = static_cast<std::size_t>(a_feature);
        if (index >= m_current.features.size())
        {
            return;
        }
        const bool supported = a_support.value_or(false);
        const auto reason = !a_support ? HardwareReason::Unknown :
                            !supported && a_constraint == HardwareReason::None ? HardwareReason::Unsupported :
                                                                                a_constraint;
        const bool available = supported && reason == HardwareReason::None;
        m_current.features[index] = {supported, available, a_requested, available && a_requested, reason};
    }

    /// @brief 出力デバイス喪失後もゲーム側の要求は維持し、無音への切り替えを通知する
    constexpr void update_audio(bool a_hasOutput) noexcept
    {
        const auto previous = m_current.status(HardwareFeature::AudioOutput);
        const bool known = previous.isSupported || a_hasOutput;
        resolve(HardwareFeature::AudioOutput, known, true,
                a_hasOutput ? HardwareReason::None :
                known ? HardwareReason::Disconnected : HardwareReason::InitializationFailed);
    }

    /// @brief 表示経路ごとの一時的な制限は呼出側で Manager のコピーに適用する
    [[nodiscard]] constexpr const HardwareSnapshot &snapshot() const noexcept { return m_current; }

  private:
    HardwareSnapshot m_current;
};
} // namespace cue

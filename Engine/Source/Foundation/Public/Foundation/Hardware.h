#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace cue
{
/// @brief Script と Play の通信でも使う識別子。既存の順序を変えず末尾に追加する
enum class HardwareFeature : std::uint32_t
{
    GraphicsDevice,
    Modern,
    MeshShader,
    InlineRayTracing,
    RayShading,
    VariableRateShading,
    RegionalShading,
    EnhancedBarriers,
    Tearing,
    WaitablePresentation,
    AudioOutput,
    HighResolutionTimer,
    JobWorkers,
    AsyncFileRead,
    Keyboard,
    Mouse,
    Count
};

/// @brief 利用できない理由と代替手段の選択を区別する
enum class HardwareReason : std::uint32_t
{
    None,
    Unknown,
    Unsupported,
    Incompatible,
    Policy,
    InitializationFailed,
    Disconnected,
    SoftwareFallback,
    Count
};

/// @brief 機器の対応、現在の経路での利用可否、要求、実際の採用を分けて公開する
struct HardwareFeatureStatus final
{
    bool isSupported = false;
    bool isAvailable = false;
    bool isRequested = false;
    bool isEnabled = false;
    HardwareReason reason = HardwareReason::Unknown;

    /// @brief 未変更の状態を Play に重複送信しない
    [[nodiscard]] bool operator==(const HardwareFeatureStatus &) const noexcept = default;
};

/// @brief 確定したフレームの所有値。機器や Host の寿命に依存しない
struct HardwareSnapshot final
{
    std::array<HardwareFeatureStatus, static_cast<std::size_t>(HardwareFeature::Count)> features{};

    /// @brief 未知の識別子には未照会の状態を返す
    [[nodiscard]] constexpr HardwareFeatureStatus status(HardwareFeature a_feature) const noexcept
    {
        const auto index = static_cast<std::size_t>(a_feature);
        return index < features.size() ? features[index] : HardwareFeatureStatus{};
    }

    /// @brief 要求または適用結果の変化を検出する
    [[nodiscard]] bool operator==(const HardwareSnapshot &) const noexcept = default;
};
} // namespace cue

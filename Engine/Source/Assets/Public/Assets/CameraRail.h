#pragma once

#include <cmath>

#include <Math/Vector3.h>

namespace cue
{
/// @brief Camera の経路再生設定。距離は World 単位、速度は Spline 各区間の倍率、ロールは度数法
struct CameraRailSettings final
{
    float startDistance = 0.0f;
    float playbackSpeed = 1.0f;
    math::float3 offset{};
    bool followTangent = true;
    float rollDegrees = 0.0f;

    /// @brief 停止を許可し、負の時間や非有限な姿勢を除外する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return std::isfinite(startDistance) && startDistance >= 0 && std::isfinite(playbackSpeed) &&
               playbackSpeed >= 0 && math::is_finite(offset) && std::isfinite(rollDegrees);
    }

    /// @brief 保存値を編集前の設定と比較する
    [[nodiscard]] bool operator==(const CameraRailSettings &) const = default;
};
} // namespace cue

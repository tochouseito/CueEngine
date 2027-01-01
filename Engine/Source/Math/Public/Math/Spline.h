#pragma once

#include <cmath>
#include <cstdint>

#include <Math/Vector3.h>
#include <Math/VectorOperations.h>

namespace cue::math
{
/// @brief 始点の指定で次の制御点までの補間方法を決める
enum class SplineInterpolation : std::uint8_t
{
    Linear,
    Hermite,
    Bezier
};

/// @brief Local 空間の制御点。両接線とも経路の進行方向に向け、長さも保持する
/// Hermite は区間の t に対する微分値、Bézier のハンドル位置は position - inTangent と
/// position + outTangent。inTangent は直前の区間、outTangent は次の区間の補間方法に従う
struct SplineControlPoint final
{
    float3 position{};
    float3 inTangent{};
    float3 outTangent{};
    SplineInterpolation interpolation = SplineInterpolation::Linear;
    // この点から次の点までの距離毎秒。開路の末尾でも閉路に戻したときの値を保持する
    float speed = 1.0f;

    /// @brief 一時停止は時間を止めて表し、各区間の所要時間は必ず有限とする
    [[nodiscard]] bool has_valid_speed() const noexcept
    {
        return std::isfinite(speed) && speed > 0.0f;
    }

    /// @brief 未使用の端点ハンドルも閉路への変更に備えて検証する
    [[nodiscard]] bool is_finite() const noexcept
    {
        return math::is_finite(position) && math::is_finite(inTangent) && math::is_finite(outTangent);
    }

    /// @brief 永続化した値や外部から渡された未定義の補間方法を拒否する
    [[nodiscard]] bool has_valid_interpolation() const noexcept
    {
        return interpolation == SplineInterpolation::Linear || interpolation == SplineInterpolation::Hermite ||
               interpolation == SplineInterpolation::Bezier;
    }

    /// @brief 制御点の保存前後で全成分を比較する
    [[nodiscard]] bool operator==(const SplineControlPoint &) const noexcept = default;
};
} // namespace cue::math

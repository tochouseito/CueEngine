#pragma once

#include <array>
#include <concepts>
#include <cstddef>

#include <Math/VectorOperations.h>

namespace cue::math
{
/// @brief 補間する値と時間の精度を揃える。回転は Quaternion の補間と正規化を使う
template <typename V, typename T>
concept CurveValue = Real<T> && (std::same_as<V, T> || (VectorType<V> && std::same_as<typename V::scalarType, T>));

/// @brief 区間の両端の値と接線から 3 次 Hermite 曲線を評価する
/// 時間は [0, 1] に正規化し、秒あたりの接線には呼出側で区間秒数を掛ける。区間外は外挿する
template <typename V, Real T>
    requires CurveValue<V, T>
[[nodiscard]] constexpr V hermite(V a_start, V a_outTangent, V a_end, V a_inTangent, T a_t) noexcept
{
    const auto u = T{1} - a_t;
    return a_start * ((T{1} + T{2} * a_t) * u * u) + a_outTangent * (a_t * u * u) +
           a_end * ((T{1} + T{2} * u) * a_t * a_t) - a_inTangent * (a_t * a_t * u);
}

/// @brief 正規化した時間に対する Hermite の傾きを返す。実時間に戻す場合は区間秒数で割る
template <typename V, Real T>
    requires CurveValue<V, T>
[[nodiscard]] constexpr V hermite_derivative(V a_start, V a_outTangent, V a_end, V a_inTangent, T a_t) noexcept
{
    const auto u = T{1} - a_t;
    return (a_end - a_start) * (T{6} * a_t * u) + a_outTangent * (u * (T{1} - T{3} * a_t)) +
           a_inTangent * (a_t * (T{3} * a_t - T{2}));
}

/// @brief 端点と制御点 2 個の 3 次 Bézier 曲線を線形補間の繰り返しで評価する
template <typename V, Real T>
    requires CurveValue<V, T>
[[nodiscard]] V cubic_bezier(const std::array<V, 4> &a_points, T a_t) noexcept
{
    const auto first = lerp(a_points[0], a_points[1], a_t);
    const auto middle = lerp(a_points[1], a_points[2], a_t);
    const auto last = lerp(a_points[2], a_points[3], a_t);
    return lerp(lerp(first, middle, a_t), lerp(middle, last, a_t), a_t);
}

/// @brief 4 × 4 の制御点 [v][u] を U 方向、V 方向の順に評価する
template <typename V, Real T>
    requires CurveValue<V, T>
[[nodiscard]] V bicubic_bezier(const std::array<std::array<V, 4>, 4> &a_points, T a_u, T a_v) noexcept
{
    std::array<V, 4> rows{};
    for (std::size_t i = 0; i < rows.size(); ++i)
    {
        rows[i] = cubic_bezier(a_points[i], a_u);
    }
    return cubic_bezier(rows, a_v);
}
} // namespace cue::math

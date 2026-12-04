#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

#include <Math/Matrix4x4.h>

namespace cue::math
{
/// @brief 位置・回転・拡縮を所有する数学型。Entity・親子・Dirty・行列 Cache は持たない
/// 既定は原点・単位回転・単位 Scale。負や零の Scale は許可するが、逆行列は存在しない場合がある
/// 任意 Thread で独立利用できる。借用は所有値の寿命まで有効、同じ値の書き換えは外部で直列化する
template <Real T = float> struct Transform final
{
    Vector3<T> position{};
    Quaternion<T> rotation{};
    Vector3<T> scale{T{1}, T{1}, T{1}};

    /// @brief 有限な S / R / T を検証し、行 Vector に S → R → T の順で作用する行列を返す
    /// 回転は変換時に単位化し、正本を変更しない。失敗時に部分行列は公開しない
    [[nodiscard]] Result<Matrix4x4<T>> to_matrix() const
    {
        if (!is_finite(position) || !is_finite(scale))
            return Result<Matrix4x4<T>>::failure(
                {ErrorCategory::InvalidArgument, "Math.Transform.to_matrix.non_finite"});
        auto matrix = rotation_matrix(rotation);
        if (!matrix.has_value())
            return Result<Matrix4x4<T>>::failure(*matrix.try_error());
        const auto result = scale_matrix(scale) * *matrix.try_value() * translation_matrix(position);
        if (!is_finite(result))
            return Result<Matrix4x4<T>>::failure({ErrorCategory::InvalidArgument, "Math.Transform.to_matrix.overflow"});
        return Result<Matrix4x4<T>>::success(result);
    }
};
using floatTransform = Transform<float>;
using doubleTransform = Transform<double>;

/// @brief 行 Vector の Affine 行列を Scale・Rotation・Translation に戻す。せん断を含む入力は拒否する
template <Real T> [[nodiscard]] Result<Transform<T>> decompose_transform(const Matrix4x4<T> &a_matrix)
{
    using transformResult = Result<Transform<T>>;
    if (!is_finite(a_matrix) || a_matrix.values[0][3] != T{0} || a_matrix.values[1][3] != T{0} ||
        a_matrix.values[2][3] != T{0} || a_matrix.values[3][3] != T{1})
    {
        return transformResult::failure({ErrorCategory::InvalidArgument, "Math.decompose_transform.affine"});
    }

    Transform<T> result;
    result.position = {a_matrix.values[3][0], a_matrix.values[3][1], a_matrix.values[3][2]};
    Vector3<T> basis[3]{};
    std::size_t count = 0;
    std::size_t first = 0;
    std::size_t missing = 0;
    for (std::size_t row = 0; row < 3; ++row)
    {
        const Vector3<T> axis{a_matrix.values[row][0], a_matrix.values[row][1], a_matrix.values[row][2]};
        const T magnitude = length(axis);
        if (!std::isfinite(magnitude))
        {
            return transformResult::failure({ErrorCategory::InvalidArgument, "Math.decompose_transform.scale"});
        }
        result.scale[row] = magnitude;
        if (magnitude == T{0})
        {
            missing = row;
            continue;
        }
        basis[row] = {axis.x / magnitude, axis.y / magnitude, axis.z / magnitude};
        first = row;
        ++count;
    }
    constexpr T k_tolerance = std::numeric_limits<T>::epsilon() * T{64};
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        if (std::abs(dot(basis[axis], basis[(axis + 1) % 3])) > k_tolerance)
        {
            return transformResult::failure({ErrorCategory::InvalidArgument, "Math.decompose_transform.shear"});
        }
    }
    if (count == 0)
    {
        return transformResult::success(result);
    }
    if (count == 1)
    {
        // Scale で消えた軸は、残った行に直交する右手系の基底で補う
        const auto &axis = basis[first];
        const auto perpendicular = std::abs(axis.x) < T{0.5} ? Vector3<T>{1, 0, 0} : Vector3<T>{0, 1, 0};
        auto normalized = normalize(cross(axis, perpendicular));
        if (!normalized.has_value())
        {
            return transformResult::failure(*normalized.try_error());
        }
        basis[(first + 1) % 3] = normalized.take_value();
        missing = (first + 2) % 3;
    }
    if (count < 3)
    {
        basis[missing] = cross(basis[(missing + 1) % 3], basis[(missing + 2) % 3]);
    }
    else if (dot(cross(basis[0], basis[1]), basis[2]) < T{0})
    {
        // 鏡映を X の負 Scale で表し、回転基底は右手系に戻す
        basis[0] = basis[0] * T{-1};
        result.scale.x = -result.scale.x;
    }

    const T diagonal[]{T{1} + basis[0].x - basis[1].y - basis[2].z,
                       T{1} - basis[0].x + basis[1].y - basis[2].z,
                       T{1} - basis[0].x - basis[1].y + basis[2].z,
                       T{1} + basis[0].x + basis[1].y + basis[2].z};
    const auto dominant = static_cast<std::size_t>(std::max_element(diagonal, diagonal + 4) - diagonal);
    // Quaternion の最大成分を使い、180 度近傍でも小さい値による除算を避ける
    const T root = std::sqrt(diagonal[dominant]);
    const T divisor = T{2} * root;
    Vector4<T> q{};
    q[dominant] = root / T{2};
    if (dominant == 3)
    {
        q.x = (basis[1].z - basis[2].y) / divisor;
        q.y = (basis[2].x - basis[0].z) / divisor;
        q.z = (basis[0].y - basis[1].x) / divisor;
    }
    else
    {
        const auto next = (dominant + 1) % 3;
        const auto last = (dominant + 2) % 3;
        q[next] = (basis[dominant][next] + basis[next][dominant]) / divisor;
        q[last] = (basis[dominant][last] + basis[last][dominant]) / divisor;
        q.w = (basis[next][last] - basis[last][next]) / divisor;
    }
    auto rotation = normalize(Quaternion<T>{q.x, q.y, q.z, q.w});
    if (!rotation.has_value())
    {
        return transformResult::failure(*rotation.try_error());
    }
    result.rotation = rotation.take_value();
    return transformResult::success(result);
}

/// @brief ワールド行列を保つ Local TRS を新しい親の座標系で計算する
template <Real T>
[[nodiscard]] Result<Transform<T>> rebase_transform(const Matrix4x4<T> &a_world, const Matrix4x4<T> &a_parent)
{
    auto parentBasis = a_parent;
    auto relative = a_world;
    // 平行移動を分け、遠い原点を含む行列で Pivot の精度を落とさない
    for (std::size_t column = 0; column < 3; ++column)
    {
        relative.values[3][column] -= a_parent.values[3][column];
        parentBasis.values[3][column] = T{0};
    }
    auto parentInverse = inverse(parentBasis);
    if (!parentInverse.has_value())
    {
        return Result<Transform<T>>::failure(*parentInverse.try_error());
    }
    return decompose_transform(relative * *parentInverse.try_value());
}

/// @brief 位置・Scale を線形、回転を最短経路の球面で補間する。係数は [0, 1] とする
template <Real T>
[[nodiscard]] Result<Transform<T>> interpolate(const Transform<T> &a_start, const Transform<T> &a_end, T a_amount)
{
    if (!is_finite(a_start.position) || !is_finite(a_end.position) || !is_finite(a_start.scale) ||
        !is_finite(a_end.scale))
        return Result<Transform<T>>::failure({ErrorCategory::InvalidArgument, "Math.interpolate.transform.non_finite"});
    auto rotation = slerp(a_start.rotation, a_end.rotation, a_amount);
    if (!rotation.has_value())
        return Result<Transform<T>>::failure(*rotation.try_error());
    return Result<Transform<T>>::success({lerp(a_start.position, a_end.position, a_amount), *rotation.try_value(),
                                          lerp(a_start.scale, a_end.scale, a_amount)});
}
} // namespace cue::math

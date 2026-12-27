#pragma once

#include <algorithm>
#include <cmath>
#include <string>

#include <Foundation/Result.h>
#include <Math/Matrix4x4.h>
#include <Math/Vector3.h>

namespace cue
{
// Shape の生成に使う World 空間の寸法。未使用の項目には最小値を適用しない
inline constexpr float k_minColliderDimension = 1.0e-4f;

/// @brief 親の拡縮と回転を含む Collider の中心と形状別の寸法
struct ColliderGeometry final
{
    math::float3 center{};
    math::float3 halfExtents{};
    float radius = 0;
    float halfHeight = 0;
};

/// @brief Scene の保存値と実行時 Component から同じ World 寸法を得る
/// 入力は呼び出し中だけ借用し、失敗時は不正な項目を返す。独立した入力なら任意 Thread で実行できる
template <typename Collider>
[[nodiscard]] Result<ColliderGeometry> resolve_collider_geometry(const Collider &a_collider,
                                                                 const math::float4x4 &a_world)
{
    using geometryResult = Result<ColliderGeometry>;
    using shapeType = decltype(a_collider.shape);
    const auto isPositive = [](float a_value) { return std::isfinite(a_value) && a_value > 0; };
    const auto isValid = [](float a_value) { return std::isfinite(a_value) && a_value >= k_minColliderDimension; };
    const auto invalid = [](const char *a_field)
    {
        return geometryResult::failure({ErrorCategory::InvalidArgument, std::string("collider.") + a_field +
                                                                            ": world dimension must be finite and >= " +
                                                                            std::to_string(k_minColliderDimension)});
    };

    // 別の形状に切り替えても復元できるよう、保存する全寸法には正の有限値を要求する
    const auto &size = a_collider.halfExtents;
    if (!isPositive(size.x) || !isPositive(size.y) || !isPositive(size.z))
    {
        return geometryResult::failure(
            {ErrorCategory::InvalidArgument, "collider.halfExtents: expected positive size"});
    }
    if (!isPositive(a_collider.radius))
    {
        return geometryResult::failure({ErrorCategory::InvalidArgument, "collider.radius: expected positive radius"});
    }
    if (!isPositive(a_collider.halfHeight))
    {
        return geometryResult::failure(
            {ErrorCategory::InvalidArgument, "collider.halfHeight: expected positive height"});
    }
    auto center = math::transform_point(a_collider.offset, a_world);
    if (!center.has_value())
    {
        return geometryResult::failure({ErrorCategory::InvalidArgument, "collider.offset: invalid world center"});
    }
    ColliderGeometry result;
    result.center = center.take_value();
    const auto &m = a_world.values;
    const math::float3 scale{std::hypot(m[0][0], m[0][1], m[0][2]), std::hypot(m[1][0], m[1][1], m[1][2]),
                             std::hypot(m[2][0], m[2][1], m[2][2])};
    switch (a_collider.shape)
    {
    case shapeType::Box:
    case shapeType::Box2D:
        // Box2D も Z の厚みを持つ Box で、運動だけを XY 平面に制限する
        result.halfExtents = {size.x * scale.x, size.y * scale.y, size.z * scale.z};
        if (!isValid(result.halfExtents.x))
        {
            return invalid("halfExtents.x");
        }
        if (!isValid(result.halfExtents.y))
        {
            return invalid("halfExtents.y");
        }
        if (!isValid(result.halfExtents.z))
        {
            return invalid("halfExtents.z");
        }
        break;
    case shapeType::Sphere:
    case shapeType::Capsule:
        result.radius =
            a_collider.radius * (a_collider.shape == shapeType::Sphere ? (std::max)({scale.x, scale.y, scale.z})
                                                                       : (std::max)(scale.x, scale.z));
        if (!isValid(result.radius))
        {
            return invalid("radius");
        }
        if (a_collider.shape == shapeType::Capsule)
        {
            result.halfHeight = a_collider.halfHeight * scale.y;
            if (!isValid(result.halfHeight))
            {
                return invalid("halfHeight");
            }
        }
        break;
    case shapeType::Mesh:
        // 実際の衝突形状はモデルの三角形で決まる
        break;
    default:
        return geometryResult::failure({ErrorCategory::InvalidArgument, "collider.shape"});
    }
    return geometryResult::success(result);
}
} // namespace cue

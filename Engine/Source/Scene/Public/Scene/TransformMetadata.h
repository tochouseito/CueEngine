#pragma once

#include <array>
#include <string_view>
#include <type_traits>
#include <variant>

#include <Foundation/PropertyMetadata.h>
#include <Math/Transform.h>

namespace cue
{
using transformFieldValue = std::variant<math::float3, math::floatQuaternion>;

/// @brief Transform の保存値を指す Field 定義。値へのアクセスに Runtime Component は不要
class TransformFieldMetadata final
{
    using vectorMember = math::float3 math::floatTransform::*;
    using rotationMember = math::floatQuaternion math::floatTransform::*;
    using fieldMember = std::variant<vectorMember, rotationMember>;

  public:
    /// @brief 所有型のメンバーから値の種別を導出し、別の種別を誤登録しない
    constexpr TransformFieldMetadata(std::string_view a_id, fieldMember a_member, PropertyAccess a_access = {})
        : property{a_id, std::holds_alternative<vectorMember>(a_member) ? PropertyValueKind::Vector3
                                                                      : PropertyValueKind::Quaternion,
                   a_access},
          m_member(a_member)
    {
    }

    const PropertyMetadata property;

    /// @brief Transform の一項目を所有値として読み取る
    [[nodiscard]] constexpr transformFieldValue read(const math::floatTransform &a_transform) const noexcept
    {
        return std::visit([&](auto a_member) -> transformFieldValue { return a_transform.*a_member; }, m_member);
    }

    /// @brief 型が一致した場合だけ項目を書き換える。姿勢全体の有効性は呼出側で検証する
    [[nodiscard]] constexpr bool write(math::floatTransform &a_transform,
                                       const transformFieldValue &a_value) const noexcept
    {
        return std::visit([&](auto a_member)
        {
            using fieldType = std::remove_cvref_t<decltype(a_transform.*a_member)>;
            if (const auto *value = std::get_if<fieldType>(&a_value))
            {
                a_transform.*a_member = *value;
                return true;
            }
            return false;
        }, m_member);
    }

    /// @brief 数学型の既定姿勢から値を取得し、編集・保存側で別の値を定義しない
    [[nodiscard]] constexpr transformFieldValue default_value() const noexcept
    {
        return read(math::floatTransform{});
    }

  private:
    fieldMember m_member;
};

// 既存 .cuescene の Key を永続 Field ID として引き継ぐ。Schema Version は Scene 全体の形式とは独立する
inline constexpr PropertyTypeMetadata k_transformType{"cue.Transform", 1};
inline constexpr std::string_view k_transformPositionId = "transform.position";
inline constexpr std::string_view k_transformRotationId = "transform.rotation";
inline constexpr std::string_view k_transformScaleId = "transform.scale";
inline constexpr std::array k_transformFields{
    TransformFieldMetadata{k_transformPositionId, &math::floatTransform::position},
    TransformFieldMetadata{k_transformRotationId, &math::floatTransform::rotation},
    TransformFieldMetadata{k_transformScaleId, &math::floatTransform::scale}};
} // namespace cue

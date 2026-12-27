#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace cue
{
/// @brief 保存・編集側が共有する値の意味。個別の ABI の数値表現は Adapter で対応付ける
enum class PropertyValueKind
{
    Invalid,
    Number,
    Boolean,
    Vector3,
    Quaternion,
    String,
    Enum,
    Vector2,
    Vector4,
    Reference
};

/// @brief 参照は同じ ID 表現でも検索先を区別する。実体の解決と寿命管理は各 Host が担う
enum class PropertyReferenceKind
{
    None,
    Scene,
    Prefab,
    Asset,
    Object
};

/// @brief 数値配列として編集・保存できる成分数。Quaternion の正規化は所有側で行う
[[nodiscard]] constexpr std::size_t property_vector_size(PropertyValueKind a_kind) noexcept
{
    switch (a_kind)
    {
    case PropertyValueKind::Vector2:
        return 2;
    case PropertyValueKind::Vector3:
        return 3;
    case PropertyValueKind::Vector4:
    case PropertyValueKind::Quaternion:
        return 4;
    default:
        return 0;
    }
}

/// @brief 編集可否と保存可否は独立する。保存値編集は両方が許可された場合だけ可能
struct PropertyAccess final
{
    bool isEditable = true;
    bool isPersistent = true;

    /// @brief Inspector から保存値を変更できるか返す
    [[nodiscard]] constexpr bool can_edit_saved_value() const noexcept
    {
        return isEditable && isPersistent;
    }
};

/// @brief 表示名や処理系に依存しない型の識別子と Schema Version。文字列は定義元から借用する
struct PropertyTypeMetadata final
{
    std::string_view typeId;
    std::uint32_t schemaVersion;

    /// @brief 新しい定義による旧データの読込だけを許す。各項目の互換性は別に確認する
    [[nodiscard]] constexpr bool accepts(PropertyTypeMetadata a_saved) const noexcept
    {
        return !typeId.empty() && typeId == a_saved.typeId && a_saved.schemaVersion != 0 &&
               a_saved.schemaVersion <= schemaVersion;
    }
};

/// @brief 型内で安定した Field ID と値の種別・アクセス。既定値は各型の所有値から取得する
/// ID は定義元より長く保持しない。UI 表示や Runtime の Object を含まない
struct PropertyMetadata final
{
    std::string_view id;
    PropertyValueKind kind;
    PropertyAccess access;
    PropertyReferenceKind reference = PropertyReferenceKind::None;
};
} // namespace cue

#pragma once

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
};

/// @brief 型内で安定した Field ID と値の種別・アクセス。既定値は各型の所有値から取得する
/// ID は定義元より長く保持しない。UI 表示や Runtime の Object を含まない
struct PropertyMetadata final
{
    std::string_view id;
    PropertyValueKind kind;
    PropertyAccess access;
};
} // namespace cue

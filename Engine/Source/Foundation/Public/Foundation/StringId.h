#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include <Foundation/Result.h>
#include <Foundation/Utf8.h>

namespace cue
{
/// @brief 実行時の名前照合用 ID。永続 Asset ID、ECS 登録 ID と区別する
struct StringId final
{
    std::uint64_t value;

    /// @brief 同じ名前空間で衝突検査を終えた ID を比較する
    [[nodiscard]] constexpr bool operator==(const StringId &) const noexcept = default;
};

/// @brief UTF-8 の生 Byte 列を 64 bit FNV-1a に変換する。大文字小文字や正規化形式を変更しない
/// 空文字、不正な UTF-8、埋め込み NUL は拒否する。入力は呼出中だけ借用し、同時呼出可能
[[nodiscard]] inline Result<StringId> make_string_id(std::string_view a_name)
{
    if (a_name.empty() || !is_valid_utf8_text(a_name))
    {
        return Result<StringId>::failure({ErrorCategory::InvalidArgument, "StringId.name"});
    }
    std::uint64_t value = 14695981039346656037ull;
    for (const auto character : a_name)
    {
        value = (value ^ static_cast<unsigned char>(character)) * 1099511628211ull;
    }
    return Result<StringId>::success({value});
}

/// @brief 利用範囲ごとに元の名前を所有し、同じ ID に別の名前が入ることを防ぐ
/// 同じ表への登録と照合は所有者側で直列化する。失敗時に旧登録を変更しない
class StringIdTable final
{
public:
    /// @brief 既存 ID に対する別名は衝突として拒否する。未登録 ID も一致とは扱わない
    [[nodiscard]] Result<void> verify(StringId a_id, std::string_view a_name) const
    {
        const auto entry = m_names.find(a_id.value);
        if (entry == m_names.end())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "StringId.unknown"});
        }
        if (entry->second != a_name)
        {
            return Result<void>::failure({ErrorCategory::InvalidState, "StringId.collision"});
        }
        return Result<void>::success();
    }

    /// @brief 正常な名前の初回登録時だけ複製し、再登録時は元の名前まで照合する
    [[nodiscard]] Result<StringId> intern(std::string_view a_name)
    {
        auto id = make_string_id(a_name);
        if (!id.has_value())
        {
            return id;
        }
        const auto value = *id.try_value();
        if (!m_names.try_emplace(value.value, a_name).second)
        {
            auto checked = verify(value, a_name);
            if (!checked.has_value())
            {
                return Result<StringId>::failure(*checked.try_error());
            }
        }
        return id;
    }

private:
    std::map<std::uint64_t, std::string> m_names;
};
} // namespace cue

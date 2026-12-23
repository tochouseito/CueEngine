#pragma once

#include <charconv>
#include <concepts>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <Foundation/Error.h>

namespace cue::text
{
/// @brief Space / Tab / CR だけを前後から除く。戻り値は入力と同じ所有者から借用する
[[nodiscard]] constexpr std::string_view trim(std::string_view a_value) noexcept
{
    const auto first = a_value.find_first_not_of(" \t\r");
    if (first == std::string_view::npos)
    {
        return {};
    }
    return a_value.substr(first, a_value.find_last_not_of(" \t\r") - first + 1);
}

struct KeyValue final
{
    std::string_view key;
    std::string_view value;
};

/// @brief 入力を借用する 1 行。空行や Comment を数えた 1 始まりの行番号を持つ
struct Line final
{
    std::string_view text;
    std::int64_t number;

    /// @brief 最初の等号だけで分割する。空の Key / Value の扱いは形式側で決定する
    [[nodiscard]] constexpr std::optional<KeyValue> key_value() const noexcept
    {
        const auto separator = text.find('=');
        if (separator == std::string_view::npos)
        {
            return std::nullopt;
        }
        return KeyValue{trim(text.substr(0, separator)), trim(text.substr(separator + 1))};
    }

    /// @brief 既存の診断名は保ち、構文エラーの診断値には元の行番号を入れる
    [[nodiscard]] Error invalid(std::string a_operation) const
    {
        return {ErrorCategory::InvalidArgument, std::move(a_operation), number};
    }
};

/// @brief 先頭の UTF-8 BOM を 1 個だけ除き、LF または CRLF 区切りで走査する
/// 文字列の検証と所有は呼出側が担う。保存された View は入力が生存する間だけ有効
class Lines final
{
public:
    /// @brief 形式ごとに上限・文字コードを検証済みの入力を借用する
    explicit constexpr Lines(std::string_view a_input) noexcept : m_remaining(a_input)
    {
        if (m_remaining.starts_with("\xef\xbb\xbf"))
        {
            m_remaining.remove_prefix(3);
        }
    }

    /// @brief 末尾改行の有無にかかわらず実際の行だけを返す。同じ走査器は直列利用する
    [[nodiscard]] constexpr std::optional<Line> next() noexcept
    {
        if (m_remaining.empty())
        {
            return std::nullopt;
        }
        const auto end = m_remaining.find('\n');
        const auto value = trim(m_remaining.substr(0, end));
        m_remaining.remove_prefix(end == std::string_view::npos ? m_remaining.size() : end + 1);
        return Line{value, ++m_line};
    }

private:
    std::string_view m_remaining;
    std::int64_t m_line = 0;
};

/// @brief 数値を Locale 非依存で行末まで読む。入力は借用し、失敗時に出力を書き換えない
/// 有限値・上下限・符号など各データ形式の制約は呼出側で検証する
template <typename T>
    requires((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>)
[[nodiscard]] bool parse_number(std::string_view a_text, T &a_value) noexcept
{
    if (a_text.empty())
    {
        return false;
    }
    T parsed{};
    const auto end = a_text.data() + a_text.size();
    const auto result = std::from_chars(a_text.data(), end, parsed);
    if (result.ec != std::errc{} || result.ptr != end)
    {
        return false;
    }
    a_value = parsed;
    return true;
}
} // namespace cue::text

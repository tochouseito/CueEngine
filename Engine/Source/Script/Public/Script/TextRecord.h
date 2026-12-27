#pragma once

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <string>
#include <string_view>

namespace cue::script
{
/// @brief 改行で完結した 1 レコードだけを受理し、余分な区切りや途中で切れた保存を検出する
[[nodiscard]] inline int record_count(std::string_view a_text) noexcept
{
    if (a_text.size() < 2 || a_text.size() > 65536 || a_text.back() != '\n')
    {
        return 0;
    }
    a_text.remove_suffix(1);
    if (a_text.front() == ' ' || a_text.back() == ' ' || a_text.find("  ") != a_text.npos ||
        a_text.find_first_of("\r\n\t") != a_text.npos || a_text.find('\0') != a_text.npos)
    {
        return 0;
    }
    return 1 + static_cast<int>(std::ranges::count(a_text, ' '));
}

/// @brief 存在しない項目には空文字を返す。呼出側が所有できる値で取り出す
[[nodiscard]] inline std::string record_field(std::string_view a_text, int a_index)
{
    if (a_index < 0 || a_index >= record_count(a_text))
    {
        return {};
    }
    a_text.remove_suffix(1);
    for (int i = 0; i < a_index; ++i)
    {
        a_text.remove_prefix(a_text.find(' ') + 1);
    }
    return std::string(a_text.substr(0, a_text.find(' ')));
}

/// @brief 数値の後ろの余剰文字やオーバーフローは指定された失敗値にする
[[nodiscard]] inline int record_number(std::string_view a_text, int a_index, int a_fallback)
{
    const auto field = record_field(a_text, a_index);
    int value = 0;
    const auto end = field.data() + field.size();
    const auto parsed = std::from_chars(field.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end ? value : a_fallback;
}

/// @brief 安定した保存キーに使える英小文字、数字、アンダースコアだけを許す
[[nodiscard]] inline bool record_key(std::string_view a_text, int a_maxBytes) noexcept
{
    return a_maxBytes > 0 && !a_text.empty() && a_text.size() <= static_cast<std::size_t>(a_maxBytes) &&
           std::ranges::all_of(a_text, [](char a_value)
           {
               return (a_value >= 'a' && a_value <= 'z') || (a_value >= '0' && a_value <= '9') || a_value == '_';
           });
}

/// @brief 小文字の UUID から空の参照と区切り位置の違う文字列を除く
[[nodiscard]] inline bool record_id(std::string_view a_text) noexcept
{
    if (a_text.size() != 36 || a_text == "00000000-0000-0000-0000-000000000000")
    {
        return false;
    }
    for (std::size_t i = 0; i < a_text.size(); ++i)
    {
        const char value = a_text[i];
        const bool separator = i == 8 || i == 13 || i == 18 || i == 23;
        if (separator ? value != '-' : !((value >= '0' && value <= '9') || (value >= 'a' && value <= 'f')))
        {
            return false;
        }
    }
    return true;
}

/// @brief 展示用の起動フラグだけを取得する。環境変数の値そのものはゲームに渡さない
[[nodiscard]] inline bool launch_flag(const std::string &a_name)
{
    if (a_name.size() > 80 || !a_name.ends_with("_EXHIBITION") ||
        !std::ranges::all_of(a_name, [](char a_char)
        {
            return (a_char >= 'A' && a_char <= 'Z') || (a_char >= '0' && a_char <= '9') || a_char == '_';
        }))
    {
        return false;
    }
#if defined(_MSC_VER)
    char value[2]{};
    std::size_t length = 0;
    return getenv_s(&length, value, sizeof(value), a_name.c_str()) == 0 && length == 2 && value[0] == '1';
#else
    const char *value = std::getenv(a_name.c_str());
    return value && std::string_view(value) == "1";
#endif
}
} // namespace cue::script

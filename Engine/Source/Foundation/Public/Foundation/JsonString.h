#pragma once

#include <string>
#include <string_view>

namespace cue
{
/// @brief 文字列を JSON の所有値へ変換し、診断や表示名から Protocol 行を追加させない
[[nodiscard]] inline std::string quote_json_string(std::string_view a_text)
{
    std::string text = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (const auto character : a_text)
    {
        const auto byte = static_cast<unsigned char>(character);
        if (character == '"' || character == '\\')
        {
            text += '\\';
            text += character;
        }
        else if (byte < 32)
        {
            text += "\\u00";
            text += hex[byte >> 4];
            text += hex[byte & 15];
        }
        else
        {
            text += character;
        }
    }
    return text + '"';
}
} // namespace cue

#pragma once

#include <array>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>

#include <Foundation/DisplaySettings.h>

namespace cue
{
/// @brief Project と起動設定で同じ並びを使い、区切り以外を十進数に限定する
[[nodiscard]] inline std::string serialize_display_settings(const DisplaySettings &a_value)
{
    return std::to_string(a_value.width) + "," + std::to_string(a_value.height) + "," +
           std::to_string(a_value.maxFps) + "," + std::to_string(static_cast<unsigned>(a_value.mode)) + "," +
           std::to_string(a_value.monitor) + "," + std::to_string(a_value.refreshHz) + "," +
           std::to_string(a_value.aspectWidth) + "," + std::to_string(a_value.aspectHeight) + "," +
           std::to_string(a_value.isVSyncEnabled) + "," + std::to_string(a_value.isTearingAllowed);
}

/// @brief 欠損、余分な項目、未知の列挙値、矛盾する設定を拒否する
[[nodiscard]] inline std::optional<DisplaySettings> parse_display_settings(std::string_view a_text) noexcept
{
    std::array<std::uint32_t, 10> fields{};
    for (std::size_t index = 0; index < fields.size(); ++index)
    {
        const auto end = a_text.find(',');
        const auto token = a_text.substr(0, end);
        if (token.empty() || (token.size() > 1 && token.front() == '0') ||
            (end == a_text.npos) != (index + 1 == fields.size()))
        {
            return {};
        }
        const auto *last = token.data() + token.size();
        const auto result = std::from_chars(token.data(), last, fields[index]);
        if (result.ec != std::errc{} || result.ptr != last)
        {
            return {};
        }
        if (end != a_text.npos)
        {
            a_text.remove_prefix(end + 1);
        }
    }
    DisplaySettings value{fields[0], fields[1], fields[2], static_cast<DisplayMode>(fields[3]), fields[4],
                          fields[5], fields[6], fields[7], fields[8] != 0, fields[9] != 0};
    if (fields[8] > 1 || fields[9] > 1 || !value.is_valid())
    {
        return {};
    }
    return value;
}
} // namespace cue

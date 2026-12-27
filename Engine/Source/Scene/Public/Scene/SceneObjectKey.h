#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <Foundation/Uuid.h>

namespace cue
{
/// @brief Play 専用の複合キー。Object ID は入力を借用し、チケット 0 は起動 Scene だけを表す
struct SceneObjectKey final
{
    std::uint64_t ticket;
    std::string_view objectId;
};

/// @brief 起動 Scene の既存 UUID と、追加 Scene の要求番号付き UUID を区別する
[[nodiscard]] inline std::optional<SceneObjectKey> parse_scene_object_key(std::string_view a_key) noexcept
{
    std::uint64_t ticket = 0;
    const auto colon = a_key.find(':');
    if (colon != std::string_view::npos)
    {
        if (colon == 0 || a_key.front() == '0')
        {
            return {};
        }
        const auto *end = a_key.data() + colon;
        const auto result = std::from_chars(a_key.data(), end, ticket);
        if (result.ptr != end || result.ec != std::errc{} || !ticket)
        {
            return {};
        }
        a_key.remove_prefix(colon + 1);
    }
    if (!is_valid_uuid_text(a_key))
    {
        return {};
    }
    return SceneObjectKey{ticket, a_key};
}

/// @brief World 内の Handle を送らず、Session 内で再利用しない要求番号と永続 UUID を組にする
[[nodiscard]] inline std::string make_scene_object_key(std::uint64_t a_ticket, std::string_view a_id)
{
    return a_ticket ? std::to_string(a_ticket) + ":" + std::string(a_id) : std::string(a_id);
}
} // namespace cue

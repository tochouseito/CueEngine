#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace cue
{
/// @brief Scope と元の名前から読み込み順に依存しない UUID を作る
[[nodiscard]] inline std::string stable_id(std::string_view a_scope, std::string_view a_name)
{
    constexpr std::uint64_t k_prime = 1099511628211ull;
    constexpr std::uint64_t k_offset = 14695981039346656037ull;
    std::uint64_t first = k_offset;
    std::uint64_t second = k_offset;
    for (const auto ch : a_scope)
    {
        first = (first ^ static_cast<unsigned char>(ch)) * k_prime;
    }
    for (const auto ch : a_name)
    {
        first = (first ^ static_cast<unsigned char>(ch)) * k_prime;
        second = (second ^ static_cast<unsigned char>(ch)) * k_prime;
    }
    for (const auto ch : a_scope)
    {
        second = (second ^ static_cast<unsigned char>(ch)) * k_prime;
    }
    // 永続キー用の非暗号学的 Hash を UUIDv8 の表記に格納し、同一 Scope 内の重複も別途検査する
    std::array<std::uint8_t, 16> bytes{};
    for (std::size_t index = 0; index < 8; ++index)
    {
        bytes[index] = static_cast<std::uint8_t>(first >> (56 - index * 8));
        bytes[index + 8] = static_cast<std::uint8_t>(second >> (56 - index * 8));
    }
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0f) | 0x80);
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3f) | 0x80);
    constexpr std::string_view k_hex = "0123456789abcdef";
    std::string id;
    id.reserve(36);
    for (std::size_t index = 0; index < bytes.size(); ++index)
    {
        if (index == 4 || index == 6 || index == 8 || index == 10)
        {
            id.push_back('-');
        }
        id.push_back(k_hex[bytes[index] >> 4]);
        id.push_back(k_hex[bytes[index] & 0x0f]);
    }
    return id;
}
} // namespace cue

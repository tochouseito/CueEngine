#pragma once

#include <array>
#include <optional>

namespace cue
{
/// @brief Game View・製品ともに、画像の外側と余白を除き左上からの正規化座標を返す
/// @param a_rect 同じ座標系で表した画像の左上 X、Y、幅、高さ
[[nodiscard]] constexpr std::optional<std::array<float, 2>>
game_pointer(float a_x, float a_y, const std::array<float, 4> &a_rect) noexcept
{
    const auto &[left, top, width, height] = a_rect;
    if (!(width > 0 && height > 0 && a_x >= left && a_y >= top && a_x < left + width && a_y < top + height))
    {
        return std::nullopt;
    }
    return std::array{(a_x - left) / width, (a_y - top) / height};
}
} // namespace cue

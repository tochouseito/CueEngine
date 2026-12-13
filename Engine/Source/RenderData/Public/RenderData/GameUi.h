#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace cue
{
inline constexpr std::size_t k_maxGameUiWidgets = 64;
inline constexpr std::size_t k_maxGameUiTextBytes = 256;

/// @brief Game View と製品 App で共有する画面上の要素
enum class GameUiKind : std::uint32_t
{
    Label,
    Button,
    Bar,
};

/// @brief 画面左上を原点とする正規化矩形と、1 Tick で確定した表示値
struct GameUiWidget final
{
    GameUiKind kind = GameUiKind::Label;
    std::array<float, 4> rect{};
    std::string text;
    float fraction = 0.0f;
    bool isHovered = false;

    /// @brief 同じ表示値の場合に Renderer が CPU 側の合成結果を再利用する
    bool operator==(const GameUiWidget &) const = default;
};

/// @brief Script と Play IPC が同じ境界で非有限値や画面外の矩形を拒否する
[[nodiscard]] inline bool valid_game_ui_rect(const std::array<float, 4> &a_rect) noexcept
{
    const auto &[x, y, width, height] = a_rect;
    return x >= 0.0f && y >= 0.0f && width > 0.0f && height > 0.0f &&
           x + width <= 1.0f && y + height <= 1.0f;
}
} // namespace cue

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace cue
{
inline constexpr std::size_t k_maxGameUiWidgets = 64;
// 製品の解像度変更確認はゲーム側の入力・描画枠を消費しない
inline constexpr std::size_t k_maxPresentedGameUiWidgets = k_maxGameUiWidgets + 1;
// 名前表の翻訳を省略せずに Scene、Script、Play IPC と描画の間で受け渡す
inline constexpr std::size_t k_maxGameUiTextBytes = 1024;

/// @brief Game View と製品 App で共有する画面上の要素
enum class GameUiKind : std::uint32_t
{
    Label,
    Button,
    Bar,
    Checkbox,
    Slider,
    Image,
};

/// @brief Scene に置いた UI の種類。Canvas は自身を描かず、子の基準矩形を提供する
enum class GameUiElementKind : std::uint8_t
{
    Canvas,
    Label,
    Button,
    Bar,
    Checkbox,
    Slider,
    Image,
};

/// @brief Canvas 直下の子を等間隔に並べる方向
enum class GameUiChildLayout : std::uint8_t
{
    Free,
    Horizontal,
    Vertical,
};

/// @brief 親 Canvas を基準に位置とサイズを保存する。offset は親の幅・高さに対する相対値
struct GameUiElement final
{
    GameUiElementKind kind = GameUiElementKind::Label;
    GameUiChildLayout childLayout = GameUiChildLayout::Free;
    std::array<float, 2> anchor{};
    std::array<float, 2> offset{};
    std::array<float, 2> size{0.25f, 0.08f};
    float spacing = 0.0f;
    float initialValue = 0.0f;
    std::string text;
    std::string textureAssetId;

    /// @brief Undo・Redo が編集前と同じ状態を区別する
    [[nodiscard]] bool operator==(const GameUiElement &) const = default;
};

/// @brief 画面左上を原点とする正規化矩形と、1 Tick で確定した表示値
struct GameUiWidget final
{
    GameUiKind kind = GameUiKind::Label;
    std::array<float, 4> rect{};
    std::string text;
    float fraction = 0.0f;
    bool isHovered = false;
    std::string textureAssetId;

    /// @brief 同じ表示値の場合に Renderer が CPU 側の合成結果を再利用する
    bool operator==(const GameUiWidget &) const = default;
};

/// @brief Script の装飾用 Label・Bar は背後へのクリックを遮らない
[[nodiscard]] inline bool hit_game_ui_button(const GameUiWidget &a_widget, float a_x, float a_y) noexcept
{
    const auto &[left, top, width, height] = a_widget.rect;
    return a_widget.kind == GameUiKind::Button && a_x >= left && a_x < left + width &&
           a_y >= top && a_y < top + height;
}

/// @brief Script と Play IPC が同じ境界で非有限値や画面外の矩形を拒否する
[[nodiscard]] inline bool valid_game_ui_rect(const std::array<float, 4> &a_rect) noexcept
{
    const auto &[x, y, width, height] = a_rect;
    return x >= 0.0f && y >= 0.0f && width > 0.0f && height > 0.0f &&
           x + width <= 1.0f && y + height <= 1.0f;
}

/// @brief 編集・保存で同じ正規化配置と表示値の範囲を検証する
[[nodiscard]] inline bool valid_game_ui_element(const GameUiElement &a_element) noexcept
{
    if (a_element.kind > GameUiElementKind::Image || a_element.childLayout > GameUiChildLayout::Vertical ||
        !(0.0f <= a_element.spacing && a_element.spacing < 1.0f) ||
        !(0.0f <= a_element.initialValue && a_element.initialValue <= 1.0f))
    {
        return false;
    }
    const float x = a_element.anchor[0] * (1.0f - a_element.size[0]) + a_element.offset[0];
    const float y = a_element.anchor[1] * (1.0f - a_element.size[1]) + a_element.offset[1];
    return 0.0f <= a_element.anchor[0] && a_element.anchor[0] <= 1.0f &&
           0.0f <= a_element.anchor[1] && a_element.anchor[1] <= 1.0f &&
           valid_game_ui_rect({x, y, a_element.size[0], a_element.size[1]}) &&
           a_element.text.size() <= k_maxGameUiTextBytes;
}
} // namespace cue

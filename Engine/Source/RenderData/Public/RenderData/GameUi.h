#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace cue
{
inline constexpr std::size_t k_maxGameUiWidgets = 64;
// 装飾は入力判定や既存部品の枠を消費しない。IPC には 1 Tick 分だけを送る
inline constexpr std::size_t k_maxGameUiShapes = 4096;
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

enum class GameUiShapeKind : std::uint32_t
{
    Rect,
    Outline,
    Line,
};

/// @brief 座標は左上原点の正規化値。矩形は XYWH、線は両端の XY。幅は論理画素
struct GameUiShape final
{
    GameUiShapeKind kind{};
    std::array<float, 4> geometry{};
    std::array<float, 4> color{};
    float thickness = 0;
    std::uint32_t layer = 0;

    /// @brief 静止した装飾の再転送を省く
    bool operator==(const GameUiShape &) const = default;
};

/// @brief Script の値を借用せず、Play と製品で同じ表示用 RGBA を使う
struct GameUiStyle final
{
    std::array<float, 4> background{}, text{}, border{}, fill{};
    float borderWidth = 0, radius = 0, padding = 0, opacity = 1;

    /// @brief 表示の変更をキャッシュへ反映する
    bool operator==(const GameUiStyle &) const = default;
};

/// @brief 非有限値や表示用 RGBA の範囲外を受け渡し前に拒否する
[[nodiscard]] inline bool valid_game_ui_color(const std::array<float, 4> &a_color) noexcept
{
    for (const auto channel : a_color)
    {
        if (!(channel >= 0 && channel <= 1))
        {
            return false;
        }
    }
    return true;
}

/// @brief 画面の外をまたぐ線や矩形も許可し、GPU での座標計算が発散する値は拒否する
[[nodiscard]] inline bool valid_game_ui_shape(const GameUiShape &a_shape) noexcept
{
    for (const auto coordinate : a_shape.geometry)
    {
        if (!(coordinate >= -16384 && coordinate <= 16384))
        {
            return false;
        }
    }
    return a_shape.kind <= GameUiShapeKind::Line && valid_game_ui_color(a_shape.color) &&
           (a_shape.kind == GameUiShapeKind::Line || (a_shape.geometry[2] > 0 && a_shape.geometry[3] > 0)) &&
           a_shape.thickness <= 16384 && (a_shape.kind == GameUiShapeKind::Rect ? a_shape.thickness == 0
                                                                                : a_shape.thickness > 0);
}

/// @brief 描画用の長さと不透明度は CPU と Shader で同じ範囲を扱う
[[nodiscard]] inline bool valid_game_ui_style(const GameUiStyle &a_style) noexcept
{
    return valid_game_ui_color(a_style.background) && valid_game_ui_color(a_style.text) &&
           valid_game_ui_color(a_style.border) && valid_game_ui_color(a_style.fill) &&
           a_style.borderWidth >= 0 && a_style.borderWidth <= 16384 && a_style.radius >= 0 &&
           a_style.radius <= 16384 && a_style.padding >= 0 && a_style.padding <= 16384 &&
           a_style.opacity >= 0 && a_style.opacity <= 1;
}

/// @brief 画面左上を原点とする正規化矩形と、1 Tick で確定した表示値
struct GameUiWidget final
{
    GameUiKind kind = GameUiKind::Label;
    std::array<float, 4> rect{};
    std::string text;
    float fraction = 0.0f;
    bool isHovered = false;
    std::string textureAssetId;
    std::optional<GameUiStyle> style;

    /// @brief 同じ表示値の場合に Renderer が CPU 側の合成結果を再利用する
    bool operator==(const GameUiWidget &) const = default;
};

/// @brief 任意のスタイルを許可する部品は Script の 3 種に限る
[[nodiscard]] inline bool valid_game_ui_style(const GameUiWidget &a_widget) noexcept
{
    return !a_widget.style || (a_widget.kind <= GameUiKind::Bar && valid_game_ui_style(*a_widget.style));
}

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

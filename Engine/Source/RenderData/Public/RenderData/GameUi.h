#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace cue
{
inline constexpr std::size_t k_maxGameUiWidgets = 64;
// 装飾は入力判定や既存部品の枠を消費しない。IPC には 1 Tick 分だけを送る
inline constexpr std::size_t k_maxGameUiShapes = 4096;
// 1 画素当たりの辺判定と Play 通信の可変長データを制限する
inline constexpr std::size_t k_maxGameUiPolygonPoints = 64;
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
    Polygon,
    Image,
};

/// @brief 座標は左上原点の正規化値。矩形は XYWH、線は両端の XY。幅は論理画素
struct GameUiShape final
{
    GameUiShapeKind kind{};
    std::array<float, 4> geometry{};
    std::array<float, 4> color{};
    float thickness = 0;
    std::uint32_t layer = 0;
    // 多角形は始点を末尾に付けずに渡す。太さ 0 は塗りつぶし
    std::vector<std::array<float, 2>> points;
    // 画像は Asset ID だけを保持し、GPU の世代は描画時に解決する
    std::string textureAssetId;
    float rotationDegrees = 0;
    std::array<float, 2> pivot{0.5f, 0.5f};
    std::array<float, 4> slices{}; // 元画像の左・上・右・下の画素数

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

/// @brief 凹形を含む単純多角形だけを受け付ける。重複点・折り返し・非隣接辺の接触を除く
[[nodiscard]] inline bool valid_game_ui_polygon(std::span<const std::array<float, 2>> a_points) noexcept
{
    const auto count = a_points.size();
    if (count < 3 || count > k_maxGameUiPolygonPoints)
    {
        return false;
    }
    for (const auto &[x, y] : a_points)
    {
        if (!(x >= -16384 && x <= 16384 && y >= -16384 && y <= 16384))
        {
            return false;
        }
    }
    const auto side = [](const auto &a, const auto &b, const auto &p)
    {
        return (double(b[0]) - a[0]) * (double(p[1]) - a[1]) - (double(b[1]) - a[1]) * (double(p[0]) - a[0]);
    };
    const auto apart = [](float a, float b, float c, float d)
    {
        return (a < c && a < d && b < c && b < d) || (a > c && a > d && b > c && b > d);
    };
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto &a = a_points[i];
        const auto &b = a_points[(i + 1) % count];
        const auto &next = a_points[(i + 2) % count];
        if (a == b || (side(a, b, next) == 0 &&
                       (double(b[0]) - a[0]) * (next[0] - double(b[0])) +
                               (double(b[1]) - a[1]) * (next[1] - double(b[1])) <= 0))
        {
            return false;
        }
        for (std::size_t j = i + 2; j < count && (i != 0 || j != count - 1); ++j)
        {
            const auto &c = a_points[j];
            const auto &d = a_points[(j + 1) % count];
            if (!apart(a[0], b[0], c[0], d[0]) && !apart(a[1], b[1], c[1], d[1]) &&
                side(a, b, c) * side(a, b, d) <= 0 && side(c, d, a) * side(c, d, b) <= 0)
            {
                return false;
            }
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
    if (!valid_game_ui_color(a_shape.color) || !(a_shape.thickness >= 0 && a_shape.thickness <= 16384) ||
        (a_shape.kind != GameUiShapeKind::Polygon && !a_shape.points.empty()) ||
        (a_shape.kind != GameUiShapeKind::Image && !a_shape.textureAssetId.empty()))
    {
        return false;
    }
    if (a_shape.kind == GameUiShapeKind::Polygon)
    {
        return valid_game_ui_polygon(a_shape.points);
    }
    if (a_shape.kind == GameUiShapeKind::Image)
    {
        for (const auto width : a_shape.slices)
        {
            if (!(width >= 0 && width <= 16384))
            {
                return false;
            }
        }
        // 製品側で転送待ちの間だけ ID を空にし、古い Descriptor の再利用を防ぐ
        return a_shape.geometry[2] > 0 && a_shape.geometry[3] > 0 && a_shape.thickness == 0 &&
               a_shape.pivot[0] >= 0 && a_shape.pivot[0] <= 1 && a_shape.pivot[1] >= 0 && a_shape.pivot[1] <= 1 &&
               std::isfinite(a_shape.rotationDegrees);
    }
    return a_shape.kind <= GameUiShapeKind::Line &&
           (a_shape.kind == GameUiShapeKind::Line || (a_shape.geometry[2] > 0 && a_shape.geometry[3] > 0)) &&
           (a_shape.kind == GameUiShapeKind::Rect ? a_shape.thickness == 0 : a_shape.thickness > 0);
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

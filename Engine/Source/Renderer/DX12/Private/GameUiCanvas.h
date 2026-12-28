#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include <Foundation/Result.h>
#include <RenderData/GameUi.h>

namespace cue::dx12
{
class GameUiText;

/// @brief 正規化された UI を出力先の画素へ変換する。入力判定には元の矩形を使う
struct GameUiCanvas final
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // 字幅の丸め誤差を文字数分累積させないよう、組版時には 1/64 画素を維持する
    int fontWidth64 = 0;
    int fontHeight64 = 0;
    int fallbackHeight = 0;
    int padding = 0;
    double pixelAspect = 1.0;

    /// @brief Game View の縦横比だけが変わった場合もキャッシュを更新する
    bool operator==(const GameUiCanvas &) const = default;
};

/// @brief a_viewAspect が 0 なら表示領域と描画先の比率は同じ。Editor の伸縮は描画前に補正する
[[nodiscard]] GameUiCanvas game_ui_canvas(std::uint32_t a_width, std::uint32_t a_height, double a_viewAspect = 0);

/// @brief 描画スレッドでフォントを再利用し、成功時だけ出力寸法の RGB 画素を返す
[[nodiscard]] Result<void> rasterize_game_ui(std::span<const GameUiWidget> a_widgets,
                                             std::vector<std::uint32_t> &a_pixels, GameUiText &a_text,
                                             const GameUiCanvas &a_canvas, bool a_mask = false);
} // namespace cue::dx12

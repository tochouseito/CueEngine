#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

#include <RenderData/GameUi.h>

namespace cue
{
using gameUiBounds = std::array<float, 4>;

/// @brief 丸めで右端・下端を超えない画面座標に収める
[[nodiscard]] inline gameUiBounds clamp_game_ui(gameUiBounds a_rect) noexcept
{
    a_rect[0] = std::clamp(a_rect[0], 0.0f, 1.0f);
    a_rect[1] = std::clamp(a_rect[1], 0.0f, 1.0f);
    a_rect[2] = std::clamp(a_rect[2], 0.0f, 1.0f - a_rect[0]);
    a_rect[3] = std::clamp(a_rect[3], 0.0f, 1.0f - a_rect[1]);
    return a_rect;
}

/// @brief 親の矩形を先に求め、子の Anchor または Canvas 配列を画面座標にする
/// @pre 検証済みの循環しない階層を渡す。rect のキャッシュは一回のレイアウト解決中だけ有効
template <typename Node>
[[nodiscard]] gameUiBounds arrange_game_ui(std::vector<Node> &a_nodes, std::size_t a_index)
{
    auto &node = a_nodes[a_index];
    if (node.rect)
    {
        return *node.rect;
    }
    const auto parent = node.parent ? arrange_game_ui(a_nodes, *node.parent) : gameUiBounds{0, 0, 1, 1};
    const auto &element = node.element;
    const auto layout = node.parent ? a_nodes[*node.parent].element.childLayout : GameUiChildLayout::Free;
    gameUiBounds result = parent;
    if (layout == GameUiChildLayout::Free)
    {
        result = {parent[0] + (element.anchor[0] * (1 - element.size[0]) + element.offset[0]) * parent[2],
                  parent[1] + (element.anchor[1] * (1 - element.size[1]) + element.offset[1]) * parent[3],
                  parent[2] * element.size[0], parent[3] * element.size[1]};
    }
    else
    {
        std::size_t count = 0;
        std::size_t before = 0;
        for (std::size_t sibling = 0; sibling < a_nodes.size(); ++sibling)
        {
            if (a_nodes[sibling].parent == node.parent)
            {
                ++count;
                before += sibling < a_index ? 1u : 0u;
            }
        }
        const std::size_t axis = layout == GameUiChildLayout::Horizontal ? 0u : 1u;
        const float spacing = a_nodes[*node.parent].element.spacing;
        const float gap = count > 1 ? parent[axis + 2] * spacing / static_cast<float>(count - 1) : 0.0f;
        const float slot = count > 1 ? parent[axis + 2] * (1.0f - spacing) / static_cast<float>(count)
                                     : parent[axis + 2];
        result[axis] += (slot + gap) * static_cast<float>(before);
        result[axis + 2] = slot;
    }
    node.rect = clamp_game_ui(result);
    return *node.rect;
}
} // namespace cue

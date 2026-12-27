#include <SceneRuntime/GameUiLayout.h>

#include <algorithm>
#include <array>
#include <new>
#include <utility>

#include <Foundation/GameInput.h>
#include <RenderData/GameUiPlacement.h>
#include <Runtime/Components/GameUiComponent.h>
#include <Runtime/World.h>

namespace cue
{
namespace
{
using uiRect = gameUiBounds;

/// @brief World の更新と描画が共有する解決済み Element。ECS の参照を保持しない
struct UiNode final
{
    EntityHandle entity;
    GameUiElement element;
    float value;
    bool isHovered;
    std::optional<std::size_t> parent;
    std::optional<uiRect> rect;
};

/// @brief Active な Element を集め、最も近い UI 親と確定した矩形を保持する
[[nodiscard]] Result<std::vector<UiNode>> arrange_ui(World &a_world, std::size_t *a_requestedWidgets = nullptr)
{
    using uiResult = Result<std::vector<UiNode>>;
    try
    {
        std::vector<UiNode> nodes;
        std::size_t omitted = 0;
        auto collected = a_world.for_each<const GameUiComponent>(
            [&](EntityHandle a_entity, const GameUiComponent &a_component) -> Result<void>
            {
                if (nodes.size() == k_maxGameUiWidgets)
                {
                    // 追加 Scene が上限を越えても現在のレイアウトは継続する
                    ++omitted;
                    return Result<void>::success();
                }
                nodes.push_back({a_entity, a_component.element, a_component.value, a_component.isHovered, {}, {}});
                return Result<void>::success();
            });
        if (!collected.has_value())
        {
            return uiResult::failure(*collected.try_error());
        }
        std::ranges::sort(nodes, {}, [](const UiNode &a_node) { return a_node.entity.index; });
        for (auto &node : nodes)
        {
            auto child = node.entity;
            for (;;)
            {
                const auto parent = a_world.parent(child);
                if (!parent.has_value())
                {
                    return uiResult::failure(*parent.try_error());
                }
                if (!*parent.try_value())
                {
                    break;
                }
                child = **parent.try_value();
                const auto found = std::ranges::lower_bound(nodes, child.index, {},
                                                            [](const UiNode &a_node) { return a_node.entity.index; });
                if (found != nodes.end() && found->entity == child)
                {
                    node.parent = static_cast<std::size_t>(found - nodes.begin());
                    break;
                }
            }
        }
        for (std::size_t index = 0; index < nodes.size(); ++index)
        {
            (void)arrange_game_ui(nodes, index);
        }
        if (a_requestedWidgets)
        {
            // Canvas は描画枠を消費しない。要素自体の上限超過は別途警告できるようにする
            *a_requestedWidgets = omitted ? k_maxGameUiWidgets + omitted :
                static_cast<std::size_t>(std::ranges::count_if(nodes, [](const UiNode &a_node)
                {
                    return a_node.element.kind != GameUiElementKind::Canvas && valid_game_ui_rect(*a_node.rect);
                }));
        }
        return uiResult::success(std::move(nodes));
    }
    catch (const std::bad_alloc &)
    {
        return uiResult::failure({ErrorCategory::PlatformFailure, "GameUi.layout.allocation"});
    }
}

/// @brief 操作を受ける要素だけを重なりの判定に残す
[[nodiscard]] bool is_interactive(GameUiElementKind a_kind) noexcept
{
    return a_kind == GameUiElementKind::Button || a_kind == GameUiElementKind::Checkbox ||
           a_kind == GameUiElementKind::Slider;
}

/// @brief 左上を含み、右下を除く領域で入力を判定する
[[nodiscard]] bool contains(const uiRect &a_rect, float a_x, float a_y) noexcept
{
    return a_x >= a_rect[0] && a_x < a_rect[0] + a_rect[2] &&
           a_y >= a_rect[1] && a_y < a_rect[1] + a_rect[3];
}
} // namespace

Result<std::vector<GameUiWidget>> extract_game_ui(World &a_world)
{
    using widgetResult = Result<std::vector<GameUiWidget>>;
    auto layout = arrange_ui(a_world);
    if (!layout.has_value())
    {
        return widgetResult::failure(*layout.try_error());
    }
    try
    {
        std::vector<GameUiWidget> widgets;
        const auto nodes = layout.take_value();
        widgets.reserve(nodes.size());
        for (const auto &node : nodes)
        {
            if (node.element.kind != GameUiElementKind::Canvas && valid_game_ui_rect(*node.rect))
            {
                // Canvas を除く保存値と Draw 種別の順序は同じ
                const auto kind = static_cast<GameUiKind>(static_cast<unsigned>(node.element.kind) - 1u);
                widgets.push_back({kind, *node.rect, node.element.text, node.value, node.isHovered,
                                   node.element.textureAssetId});
            }
        }
        return widgetResult::success(std::move(widgets));
    }
    catch (const std::bad_alloc &)
    {
        return widgetResult::failure({ErrorCategory::PlatformFailure, "GameUi.snapshot.allocation"});
    }
}

Result<bool> update_game_ui(World &a_world, const GameInputFrame &a_input, std::optional<EntityHandle> &a_capture,
                            std::size_t *a_requestedWidgets, GameUiFocus *a_focus)
{
    auto layout = arrange_ui(a_world, a_requestedWidgets);
    if (!layout.has_value())
    {
        return Result<bool>::failure(*layout.try_error());
    }
    const auto nodes = layout.take_value();
    const auto find = [&](float a_x, float a_y) -> std::optional<EntityHandle>
    {
        for (const auto &node : nodes)
        {
            if (is_interactive(node.element.kind) && contains(*node.rect, a_x, a_y))
            {
                return node.entity;
            }
        }
        return std::nullopt;
    };
    if (!a_input.isCaptured || a_input.didReset || !a_input.is_down(GameMouseButton::Left) ||
        (a_capture && std::ranges::find(nodes, *a_capture, &UiNode::entity) == nodes.end()))
    {
        a_capture.reset();
    }
    const auto hovered = a_input.isCaptured && a_input.hasPointer ? find(a_input.pointerX, a_input.pointerY)
                                                                 : std::nullopt;
    const auto pressed = a_input.isCaptured && !a_input.didReset && a_input.hasPointerPress &&
                         a_input.was_pressed(GameMouseButton::Left)
        ? find(a_input.pointerPressX, a_input.pointerPressY) : std::nullopt;
    // フォーカスは表示中かつ操作できる Entity に限定する。Scene の破棄後に古い世代を残さない
    auto pressed_key = [&](GameKey a_key)
    {
        if (!a_focus || !a_input.isCaptured || a_input.didReset || !a_input.was_pressed(a_key))
        {
            return false;
        }
        a_focus->captured[static_cast<std::size_t>(a_key)] = true;
        return true;
    };
    if (a_focus)
    {
        if (!a_input.isCaptured || a_input.didReset)
        {
            *a_focus = {};
        }
        else
        {
            if (a_input.was_pressed(GameMouseButton::Left))
            {
                a_focus->selected = pressed;
            }
            std::array<EntityHandle, k_maxGameUiWidgets> controls{};
            std::size_t count = 0;
            for (const auto &node : nodes)
            {
                if (is_interactive(node.element.kind) && valid_game_ui_rect(*node.rect))
                {
                    controls[count++] = node.entity;
                }
            }
            std::size_t index = 0;
            while (index < count && controls[index] != a_focus->selected)
            {
                ++index;
            }
            if (index == count)
            {
                a_focus->selected.reset();
            }
            if (count && pressed_key(GameKey::Tab))
            {
                const auto reverse = a_input.is_down(GameKey::LeftShift) || a_input.is_down(GameKey::RightShift);
                const auto previous = index == 0 ? count - 1 : index - 1;
                const auto next = index + 1 >= count ? 0 : index + 1;
                a_focus->selected = controls[reverse ? previous : next];
            }
        }
    }
    bool consumed = false;
    for (const auto &node : nodes)
    {
        auto component = a_world.get_component<GameUiComponent>(node.entity);
        if (!component.has_value())
        {
            return Result<bool>::failure(*component.try_error());
        }
        auto &ui = **component.try_value();
        const bool focused = a_focus && a_focus->selected == node.entity;
        ui.isHovered = hovered == node.entity || focused;
        const bool isPressed = pressed == node.entity;
        // 同時押しでも両方の入力を UI 側で消費する
        const bool canActivate = focused && node.element.kind != GameUiElementKind::Slider;
        const bool enter = canActivate && pressed_key(GameKey::Enter);
        const bool space = canActivate && pressed_key(GameKey::Space);
        const bool activate = enter || space;
        switch (node.element.kind)
        {
        case GameUiElementKind::Button:
            ui.value = (isPressed || activate) ? 1.0f : 0.0f;
            consumed = consumed || isPressed;
            break;
        case GameUiElementKind::Checkbox:
            if (isPressed || activate)
            {
                ui.value = ui.value >= 0.5f ? 0.0f : 1.0f;
                consumed = consumed || isPressed;
            }
            break;
        case GameUiElementKind::Slider:
            if (isPressed)
            {
                a_capture = node.entity;
            }
            if ((isPressed || (a_capture == node.entity && a_input.hasPointer)) && (*node.rect)[2] > 0)
            {
                const auto x = isPressed ? a_input.pointerPressX : a_input.pointerX;
                ui.value = std::clamp((x - (*node.rect)[0]) / (*node.rect)[2], 0.0f, 1.0f);
                consumed = true;
            }
            else if (focused)
            {
                constexpr float k_step = 0.05f;
                const float positive = pressed_key(GameKey::Right) ? k_step : 0.0f;
                const float negative = pressed_key(GameKey::Left) ? k_step : 0.0f;
                ui.value = std::clamp(ui.value + positive - negative, 0.0f, 1.0f);
            }
            break;
        default:
            break;
        }
    }
    return Result<bool>::success(consumed);
}
} // namespace cue

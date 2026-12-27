#pragma once

#include <array>

#include <EditorUi/EditorUi.h>

namespace cue
{
/// @brief UI エディターと Inspector で保存形式と同じ種類・順序を使う
[[nodiscard]] inline auto game_ui_kind_labels(const EditorUiContext &a_context)
{
    return std::array{a_context.text("Canvas", "キャンバス"), a_context.text("Label", "ラベル"),
                      a_context.text("Button", "ボタン"), a_context.text("Bar", "バー"),
                      a_context.text("Checkbox", "チェックボックス"), a_context.text("Slider", "スライダー"),
                      a_context.text("Image", "画像")};
}
} // namespace cue

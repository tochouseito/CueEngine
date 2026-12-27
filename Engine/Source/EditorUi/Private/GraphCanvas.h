#pragma once

#include <algorithm>

#include <imgui.h>

namespace cue
{
/// @brief ノードをドラッグしても接続先の値や描画順は変えない
inline void move_graph_node(const char *a_name, ImVec2 a_origin, ImVec2 a_size, ImVec2 &a_offset)
{
    ImGui::SetCursorScreenPos({a_origin.x + a_offset.x, a_origin.y + a_offset.y});
    ImGui::InvisibleButton(a_name, a_size);
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
    {
        const auto delta = ImGui::GetIO().MouseDelta;
        a_offset.x = std::clamp(a_offset.x + delta.x, -70.0f, 120.0f);
        a_offset.y = std::clamp(a_offset.y + delta.y, -15.0f, 150.0f);
    }
}

/// @brief 始点と終点のピンを滑らかな接続線で結ぶ
inline void draw_graph_link(ImVec2 a_output, ImVec2 a_input, ImU32 a_color)
{
    const auto distance = std::max(20.0f, (a_input.x - a_output.x) * 0.5f);
    ImGui::GetWindowDrawList()->AddBezierCubic(a_output, {a_output.x + distance, a_output.y},
                                               {a_input.x - distance, a_input.y}, a_input, a_color, 2.0f);
}
} // namespace cue

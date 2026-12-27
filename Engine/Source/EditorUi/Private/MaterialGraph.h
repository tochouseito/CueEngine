#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <string>

#include <imgui.h>

#include "EditorUiPanels.h"
#include "GraphCanvas.h"

namespace cue
{
/// @brief 各ノードは既存の .cuemat と同じ参照を編集する。未接続の既定値はシェーダーの定義を使う
struct MaterialInput final
{
    const char *label;
    TextureColorSpace space;
    std::optional<std::string> *texture;
};

/// @brief Texture 命令のスロット順と同じ並びで、編集中の参照を借用する
inline auto material_inputs(const EditorUiContext &a_context, EditorUiState &a_state)
{
    using enum TextureColorSpace;
    auto &surface = a_state.materialSurface;
    return std::array<MaterialInput, 7>{
        {{a_context.text("Base Color", "ベースカラー"), Srgb, &a_state.baseColorTexture},
         {a_context.text("Metallic / Roughness", "金属 / 粗さ"), Linear, &a_state.metallicRoughnessTexture},
         {a_context.text("Normal", "法線"), Linear, &surface.normalTexture},
         {a_context.text("Occlusion", "遮蔽"), Linear, &surface.occlusionTexture},
         {a_context.text("Emission", "発光"), Srgb, &surface.emissiveTexture},
         {a_context.text("Anisotropy", "異方性"), Linear, &surface.anisotropyTexture},
         {a_context.text("Coat normal", "膜の法線"), Linear, &surface.coatNormalTexture}}};
}

/// @brief 不正な参照を表示した状態でも、切断や正常なマップの割り当てで修復できるようにする
inline bool validate_material_inputs(const EditorUiContext &a_context, EditorUiState &a_state)
{
    bool valid = true;
    for (const auto &input : material_inputs(a_context, a_state))
    {
        if (!*input.texture || (input.texture == &a_state.metallicRoughnessTexture && !a_state.isEditingPbrMaterial))
        {
            continue;
        }
        const auto texture = std::ranges::find(a_context.textures, **input.texture, &TextureAsset::assetId);
        if (texture == a_context.textures.end() || texture->colorSpace != input.space || texture->isCube)
        {
            ImGui::TextColored({1, 0.49f, 0.32f, 1}, "%s  %s (%s)", input.label,
                               a_context.text("Missing or incompatible 2D texture", "参照先または色空間が不正です"),
                               input.texture->value().c_str());
            valid = false;
        }
    }
    return valid;
}

/// @brief 左の参照を出力の入力ピンへドラッグして接続し、右クリックで接続を解除する
inline void draw_material_map_graph(const EditorUiContext &a_context, EditorUiState &a_state)
{
    const auto inputs = material_inputs(a_context, a_state);
    const float unit = ImGui::GetTextLineHeightWithSpacing();
    ImGui::TextWrapped(
        "%s", a_context.text("Drag a map to an input. Right-click the input to disconnect.",
                             "マップを入力ピンにドラッグして接続します。入力ピンを右クリックすると切断します。"));
    if (ImGui::BeginChild("##MaterialMaps", {unit * 25.0f, unit * 15.0f}, ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_HorizontalScrollbar))
    {
        const auto origin = ImGui::GetCursorScreenPos();
        ImGui::Dummy({unit * 24, unit * 14});
        auto *draw = ImGui::GetWindowDrawList();
        const auto background = ImGui::GetColorU32(ImGuiCol_FrameBg);
        const auto title = ImGui::GetColorU32(ImGuiCol_Text);
        auto &offsets = a_state.materialNodeOffsets;
        const ImVec2 root{origin.x + unit * 15, origin.y + unit};
        move_graph_node("##SurfaceNode", root, {unit * 8, unit}, offsets.back());
        const ImVec2 output{root.x + offsets.back().x, root.y + offsets.back().y};
        draw->AddRectFilled(output, {output.x + unit * 8.5f, output.y + unit * 12.6f}, background, 5);
        draw->AddText({output.x + 8, output.y + 2}, title, a_context.text("Surface", "表面出力"));
        for (int index = 0; index < static_cast<int>(inputs.size()); ++index)
        {
            ImGui::PushID(index);
            const auto &node = inputs[index];
            const auto source =
                std::ranges::find(a_context.textures, node.texture->value_or(""), &TextureAsset::assetId);
            const bool connected = source != a_context.textures.end();
            const auto color =
                node.space == TextureColorSpace::Srgb ? IM_COL32(242, 178, 69, 255) : IM_COL32(97, 184, 229, 255);
            const ImVec2 pos{origin.x + unit, origin.y + unit * (1 + index * 1.8f)};
            move_graph_node("##SourceNode", pos, {unit * 8 - 6, unit * 1.35f}, offsets[index]);
            const ImVec2 at{pos.x + offsets[index].x, pos.y + offsets[index].y};
            const ImVec2 pin{at.x + unit * 8, at.y + unit * 0.7f};
            const ImVec2 socket{output.x, output.y + unit * (1.7f + index * 1.6f)};
            draw->AddRectFilled(at, {pin.x, at.y + unit * 1.4f}, background, 4);
            draw->PushClipRect(at, {pin.x - 6, at.y + unit * 1.4f}, true);
            const auto label = connected ? source->source.filename() : std::string(a_context.text("None", "なし"));
            draw->AddText({at.x + 6, at.y + unit * 0.25f}, title, label.c_str());
            draw->PopClipRect();
            if (connected && (index != 1 || a_state.isEditingPbrMaterial))
            {
                draw_graph_link(pin, socket, color);
            }
            draw->AddCircleFilled(pin, 5, color);
            draw->AddCircleFilled(socket, 5, color);
            draw->AddText({socket.x + 10, socket.y - unit * 0.42f}, title, node.label);
            ImGui::SetCursorScreenPos({pin.x - 4, pin.y - 8});
            ImGui::InvisibleButton("##MapOutput", {16, 16});
            if (connected && ImGui::BeginDragDropSource())
            {
                ImGui::SetDragDropPayload("CUE_MATERIAL_MAP", &index, sizeof(index));
                ImGui::TextUnformatted(label.c_str());
                draw_graph_link(pin, ImGui::GetMousePos(), color);
                ImGui::EndDragDropSource();
            }
            ImGui::SetCursorScreenPos({socket.x - 9, socket.y - 9});
            ImGui::InvisibleButton("##MapInput", {unit * 8, 18});
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
            {
                node.texture->reset();
            }
            if (ImGui::BeginDragDropTarget())
            {
                if (const auto *payload = ImGui::AcceptDragDropPayload("CUE_MATERIAL_MAP"))
                {
                    const int id = *static_cast<const int *>(payload->Data);
                    if (id >= 0 && id < static_cast<int>(inputs.size()) && inputs[id].space == node.space)
                    {
                        *node.texture = *inputs[id].texture;
                        if (index == 1)
                        {
                            a_state.isEditingPbrMaterial = true;
                        }
                    }
                }
                ImGui::EndDragDropTarget();
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    if (ImGui::SmallButton(a_context.text("Reset graph layout", "ノードの位置をリセット")))
    {
        a_state.materialNodeOffsets = {};
    }
}

/// @brief Material や関数の接続、インスタンスの上書きを Inspector の未適用データに反映する
void draw_material_graph(const EditorUiContext &a_context, EditorUiState &a_state);

/// @brief 折り畳み中も不正な式のプレビューや保存を止め、該当する関数とノードを示す
[[nodiscard]] bool validate_material_graph(const EditorUiContext &a_context, EditorUiState &a_state);
} // namespace cue

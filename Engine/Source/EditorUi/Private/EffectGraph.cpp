#include "EffectPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <imgui_internal.h>

#include "EffectGraphUi.h"

namespace cue
{
namespace
{
struct Socket final
{
    ImGuiID canvas;
    unsigned source;
};

/// @brief 既存の接続は前方参照だけ許可する。入力の切り替え中も必ず評価可能な式を保つ
void input_pin(EffectModule &a_module, unsigned a_index, unsigned a_slot, ImGuiID a_canvas)
{
    auto &source = effect_graph_ui::pin(a_module.graph[a_index], a_slot);
    char caption[24];
    std::snprintf(caption, sizeof(caption), "%c  %02u###pin%u", int('A' + a_slot), source + 1, a_slot);
    if (ImGui::Button(caption, {56, 0}))
    {
        effect_graph_ui::connect(a_module, a_index, a_slot, source, true);
    }
    if (ImGui::BeginDragDropTarget())
    {
        if (const auto *payload = ImGui::AcceptDragDropPayload("CUE_FX_SOCKET"))
        {
            if (payload->DataSize == sizeof(Socket))
            {
                Socket link{};
                std::memcpy(&link, payload->Data, sizeof(link));
                if (link.canvas == a_canvas && link.source < a_index)
                {
                    effect_graph_ui::connect(a_module, a_index, a_slot, link.source, false);
                }
            }
        }
        ImGui::EndDragDropTarget();
    }
}

/// @brief 各ノードは先行入力の右に配置し、手動移動後はレイアウトを維持する
void draw_canvas(EffectModule &a_module, std::span<const char *const> a_labels, bool a_reset)
{
    auto &graph = a_module.graph;
    const auto id = ImGui::GetID("GraphCanvas");
    const auto start = ImGui::GetCursorScreenPos();
    const auto size = ImGui::GetContentRegionAvail();
    auto *draw = ImGui::GetWindowDrawList();
    auto *storage = ImGui::GetStateStorage();
    const auto panX = ImGui::GetID("PanX");
    const auto panY = ImGui::GetID("PanY");
    ImVec2 pan{storage->GetFloat(panX), storage->GetFloat(panY)};
    if (a_reset)
    {
        pan = {};
    }
    if (ImGui::IsWindowHovered() && ImGui::IsMouseDragging(ImGuiMouseButton_Middle))
    {
        pan.x += ImGui::GetIO().MouseDelta.x;
        pan.y += ImGui::GetIO().MouseDelta.y;
    }
    storage->SetFloat(panX, pan.x);
    storage->SetFloat(panY, pan.y);
    for (float x = std::fmod(pan.x, 24.0f); x < size.x; x += 24.0f)
    {
        for (float y = std::fmod(pan.y, 24.0f); y < size.y; y += 24.0f)
        {
            draw->AddCircleFilled({start.x + x, start.y + y}, 1.1f, IM_COL32(116, 158, 174, 64));
        }
    }

    const float unit = ImGui::GetFrameHeightWithSpacing();
    const float width = (std::max)(262.0f, ImGui::GetFontSize() * 14.0f);
    const float height = 3 * unit + 12;
    std::array<unsigned, k_maxEffectExpressions> levels{};
    std::array<unsigned, k_maxEffectExpressions> rows{};
    std::array<ImVec2, k_maxEffectExpressions> positions{};
    for (std::size_t i = 0; i < graph.size(); ++i)
    {
        const auto &node = graph[i];
        const auto inputs = effect_input_count(node.op);
        const unsigned level = inputs == 0 ? 0
                                           : (std::max)({levels[node.left], inputs > 1 ? levels[node.right] : 0u,
                                                         inputs > 2 ? levels[node.third] : 0u}) +
                                                 1;
        levels[i] = level;
        ImGui::PushID(int(i));
        const auto x = ImGui::GetID("x");
        const auto y = ImGui::GetID("y");
        if (a_reset || storage->GetInt(ImGui::GetID("placed")) == 0)
        {
            storage->SetInt(ImGui::GetID("placed"), 1);
            storage->SetFloat(x, 16 + (width + 48) * level);
            storage->SetFloat(y, 20 + (height + 38) * rows[level]);
        }
        ++rows[level];
        positions[i] = {start.x + pan.x + storage->GetFloat(x), start.y + pan.y + storage->GetFloat(y)};
        ImGui::PopID();
    }

    // 先に線を描いて、ノードを移動しても接続先の入力欄を線で隠さない
    constexpr auto cyan = IM_COL32(82, 209, 232, 255);
    constexpr auto amber = IM_COL32(248, 188, 94, 255);
    const float socketY = 2.5f * unit + 4;
    for (std::size_t i = 0; i < graph.size(); ++i)
    {
        auto &node = graph[i];
        for (unsigned pin = 0; pin < effect_input_count(node.op); ++pin)
        {
            const auto &source = positions[effect_graph_ui::pin(node, pin)];
            const ImVec2 p{source.x + width, source.y + socketY};
            const ImVec2 q{positions[i].x, positions[i].y + socketY + (float(pin) - 1) * 9};
            const float tangent = (std::max)(30.0f, (q.x - p.x) * 0.45f);
            draw->AddBezierCubic(p, {p.x + tangent, p.y}, {q.x - tangent, q.y}, q, pin ? amber : cyan, 2.0f);
        }
    }
    const auto widths = effect_graph_widths(graph);
    if (!widths)
    {
        return;
    }
    for (std::size_t i = 0; i < graph.size(); ++i)
    {
        auto &node = graph[i];
        const auto p = positions[i];
        const bool last = a_module.outputs.empty() ? i + 1 == graph.size()
                                                   : std::ranges::any_of(a_module.outputs, [i](const auto &a_output)
                                                                         { return a_output.node == i; });
        const auto accent = last ? amber : cyan;
        ImGui::PushID(int(i));
        draw->AddRectFilled(p, {p.x + width, p.y + height}, IM_COL32(32, 43, 57, 255), 6);
        draw->AddRect(p, {p.x + width, p.y + height}, accent, 6);
        ImGui::SetCursorScreenPos({p.x + 6, p.y + 3});
        ImGui::InvisibleButton("##Move", {width - 12, unit - 2});
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        {
            const auto delta = ImGui::GetIO().MouseDelta;
            storage->SetFloat(ImGui::GetID("x"), p.x - start.x - pan.x + delta.x);
            storage->SetFloat(ImGui::GetID("y"), p.y - start.y - pan.y + delta.y);
        }
        char header[48];
        std::snprintf(header, sizeof(header), "%02u    FLOAT%u   %s", unsigned(i + 1), (*widths)[i],
                      last ? "OUTPUT" : "");
        draw->AddText({p.x + 10, p.y + 6}, accent, header);
        ImGui::SetCursorScreenPos({p.x + 7, p.y + unit + 4});
        ImGui::SetNextItemWidth(width - 14);
        if (ImGui::BeginCombo("##Function", a_labels[std::size_t(node.op)]))
        {
            for (std::size_t op = 0; op < a_labels.size(); ++op)
            {
                const auto value = EffectMath(op);
                if ((i > 0 || !effect_input_count(value)) && ImGui::Selectable(a_labels[op], node.op == value) &&
                    value != node.op)
                {
                    effect_graph_ui::change_op(a_module, i, value);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SetCursorScreenPos({p.x + 7, p.y + 2 * unit + 4});
        effect_graph_ui::draw_literal(node, width - 78);
        for (unsigned pin = 0; pin < effect_input_count(node.op); ++pin)
        {
            if (pin)
            {
                ImGui::SameLine();
            }
            draw->AddCircleFilled({p.x, p.y + socketY + (float(pin) - 1) * 9}, 4, pin ? amber : cyan);
            input_pin(a_module, unsigned(i), pin, id);
        }
        ImGui::SetCursorScreenPos({p.x + width - 56, p.y + 2 * unit + 4});
        ImGui::Button("OUT", {49, 0});
        draw->AddCircleFilled({p.x + width, p.y + socketY}, 4, cyan);
        if (ImGui::BeginDragDropSource())
        {
            const Socket socket{id, unsigned(i)};
            ImGui::SetDragDropPayload("CUE_FX_SOCKET", &socket, sizeof(socket));
            ImGui::Text("Float %u", unsigned(i + 1));
            ImGui::EndDragDropSource();
            draw->AddLine({p.x + width, p.y + socketY}, ImGui::GetIO().MousePos, cyan, 2);
        }
        ImGui::PopID();
    }
}
} // namespace

void draw_effect_graph(const EditorUiContext &a_context, EffectModule &a_module, std::span<const char *const> a_labels)
{
    auto *store = ImGui::GetStateStorage();
    const auto key = ImGui::GetID("GraphOpen");
    bool open = store->GetBool(key);
    if (ImGui::Button(a_context.text("Open Graph###OpenGraph", "グラフを開く###OpenGraph")))
    {
        open = true;
    }
    if (!open)
    {
        return;
    }

    char title[96];
    std::snprintf(title, sizeof(title), "%s###Graph%08x", a_context.text("Module Graph", "モジュールグラフ"), key);
    const auto area = ImGui::GetMainViewport()->WorkSize;
    ImGui::SetNextWindowSize({area.x * 0.72f, area.y * 0.54f}, ImGuiCond_FirstUseEver);
    // グラフが前面のときも保存・Undo のショートカットをシーンへ渡さない
    ImGui::SetNextWindowClass(&ImGui::GetCurrentWindow()->WindowClass);
    if (ImGui::Begin(title, &open, ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse))
    {
        auto &graph = a_module.graph;
        if (graph.size() < k_maxEffectExpressions && ImGui::Button(a_context.text("+ Node", "＋ ノード")))
        {
            graph.push_back({EffectMath::Saturate, unsigned(graph.size() - 1)});
        }
        if (effect_graph_ui::removable(a_module))
        {
            ImGui::SameLine();
            if (ImGui::Button(a_context.text("Remove last", "末尾を削除")))
            {
                graph.pop_back();
            }
        }
        ImGui::SameLine();
        const bool reset = ImGui::Button(a_context.text("Arrange", "自動配置"));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", a_context.text("Middle drag to pan. Connect OUT to a later A, B or C.",
                                               "中ドラッグで移動。OUT から後の番号の A・B・C に接続"));
        if (ImGui::BeginChild("##Canvas", {}, ImGuiChildFlags_Borders,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        {
            draw_canvas(a_module, a_labels, reset);
        }
        ImGui::EndChild();
    }
    ImGui::End();
    store->SetBool(key, open);
}
} // namespace cue

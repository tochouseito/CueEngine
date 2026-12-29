#include "MaterialGraph.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include <Assets/MaterialGraph.h>

#include "EditorUiPanels.h"
#include "GraphCanvas.h"

namespace cue
{
namespace
{
using enum MaterialOperation;

// MaterialOperation と同じ順序。関数呼び出しのピンだけは仮引数の個数で決まる
struct OperationInfo final
{
    const char *label;
    unsigned inputs;
};

constexpr std::array<OperationInfo, static_cast<unsigned>(UVTransform) + 1> k_operations{
    {{"Constant", 0},     {"Texture", 1}, {"UV", 0},        {"Time", 0},      {"World Position", 0},
     {"World Normal", 0}, {"Add", 2},     {"Subtract", 2},  {"Multiply", 2},  {"Lerp", 3},
     {"Saturate", 1},     {"Sin", 1},     {"One Minus", 1}, {"Abs", 1},       {"Frac", 1},
     {"Dot3", 2},         {"Channel", 1}, {"Fresnel", 0},   {"Parameter", 0}, {"Function Input", 0},
     {"Function Call", 0}, {"SmoothStep", 3}, {"Power", 2}, {"Panner", 3}, {"Rotator", 3},
     {"UV Transform", 3}}};

constexpr std::array k_outputLabels{"Base RGB", "Metallic", "Roughness", "Emission RGB", "Opacity"};
constexpr std::array k_argumentLabels{"A", "B", "C"};
constexpr auto k_accent = IM_COL32(92, 200, 232, 255);
constexpr auto k_outputColor = IM_COL32(242, 179, 76, 255);

/// @brief コピー時や追加時も関数名とパラメーター名を同じグラフ内で区別できるようにする
std::string unique_name(const MaterialGraph &a_graph, const std::string &a_base)
{
    for (unsigned i = 1;; ++i)
    {
        const auto name = a_base + std::to_string(i);
        if (std::ranges::find(a_graph.nodes, name, &MaterialNode::name) == a_graph.nodes.end() &&
            std::ranges::find(a_graph.functions, name, &MaterialFunction::name) == a_graph.functions.end())
        {
            return name;
        }
    }
}

/// @brief 仮引数の順番を変更するときは、同じ関数のすべての呼出元も更新する
void remove_argument(MaterialGraph &a_graph, unsigned a_function, unsigned a_slot)
{
    for (auto &node : a_graph.functions[a_function].nodes)
    {
        if (node.op == FunctionInput && node.slot > a_slot)
        {
            --node.slot;
        }
    }
    for (auto &call : a_graph.nodes)
    {
        if (call.op == FunctionCall && call.slot == a_function)
        {
            for (auto pin = a_slot; pin + 1 < call.inputs.size(); ++pin)
            {
                call.inputs[pin] = call.inputs[pin + 1];
            }
            call.inputs.back() = k_noMaterialInput;
        }
    }
}

/// @brief 削除したノードへの参照だけを外し、後続ノードの番号と出力を一緒に詰める
void remove_node(MaterialGraph &a_graph, unsigned a_function, unsigned a_index)
{
    const bool isMain = a_function == k_noMaterialInput;
    auto &nodes = isMain ? a_graph.nodes : a_graph.functions[a_function].nodes;
    const auto &removed = nodes[a_index];
    if (removed.op == Parameter)
    {
        std::erase_if(a_graph.overrides, [&](const auto &a_item) { return a_item.name == removed.name; });
    }
    if (!isMain && removed.op == FunctionInput)
    {
        remove_argument(a_graph, a_function, removed.slot);
    }
    nodes.erase(nodes.begin() + a_index);
    const auto shift = [a_index](std::uint32_t &a_source)
    {
        if (a_source == a_index)
        {
            a_source = k_noMaterialInput;
        }
        else if (a_source != k_noMaterialInput && a_source > a_index)
        {
            --a_source;
        }
    };
    for (auto &node : nodes)
    {
        std::ranges::for_each(node.inputs, shift);
    }
    if (isMain)
    {
        std::ranges::for_each(a_graph.outputs, shift);
        shift(a_graph.opacity);
    }
    else
    {
        shift(a_graph.functions[a_function].output);
    }
}

/// @brief 保存可能な長さまで名前を入力し、重複した名前で既存の上書きを奪わないようにする
void edit_name(MaterialGraph &a_graph, std::string &a_name, bool a_parameter)
{
    std::array<char, k_maxMaterialNameBytes + 1> name{};
    a_name.copy(name.data(), name.size() - 1);
    if (!ImGui::InputText("##Name", name.data(), name.size()))
    {
        return;
    }
    const std::string next(name.data());
    if (a_parameter &&
        std::ranges::any_of(a_graph.nodes, [&](const MaterialNode &a_node)
                            { return a_node.op == Parameter && &a_node.name != &a_name && a_node.name == next; }))
    {
        return;
    }
    if (a_parameter)
    {
        for (auto &item : a_graph.overrides)
        {
            if (item.name == a_name)
            {
                item.name = next;
            }
        }
    }
    a_name = next;
}

/// @brief 関数は編集対象を切り替えて再利用し、使用中の関数は削除しない
void draw_function_picker(const EditorUiContext &a_context, MaterialGraph &a_graph, std::uint32_t &a_active)
{
    auto &functions = a_graph.functions;
    const auto *main = a_context.text("Surface", "表面出力");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    if (ImGui::BeginCombo("##GraphTarget", a_active < functions.size() ? functions[a_active].name.c_str() : main))
    {
        if (ImGui::Selectable(main, a_active == k_noMaterialInput))
        {
            a_active = k_noMaterialInput;
        }
        for (unsigned i = 0; i < functions.size(); ++i)
        {
            ImGui::PushID(int(i));
            if (ImGui::Selectable(functions[i].name.c_str(), a_active == i))
            {
                a_active = i;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    {
        const EditorDisabledScope full(functions.size() >= k_maxMaterialFunctions);
        if (ImGui::Button(a_context.text("+ Function###AddFunction", "＋ 関数###AddFunction")))
        {
            functions.push_back({unique_name(a_graph, "Function")});
            a_active = unsigned(functions.size() - 1);
        }
    }
    if (a_active < functions.size())
    {
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
        edit_name(a_graph, functions[a_active].name, false);
        ImGui::SameLine();
        const bool inUse = std::ranges::any_of(a_graph.nodes, [&](const auto &a_node)
                                               { return a_node.op == FunctionCall && a_node.slot == a_active; });
        const EditorDisabledScope disabled(inUse);
        if (ImGui::Button(a_context.text("Remove function", "関数を削除")))
        {
            functions.erase(functions.begin() + a_active);
            for (auto &node : a_graph.nodes)
            {
                if (node.op == FunctionCall && node.slot > a_active)
                {
                    --node.slot;
                }
            }
            a_active = k_noMaterialInput;
        }
    }
}

/// @brief 元の Asset ID に依存しないコピーを作成し、現在の Material への適用まで保存しない
void draw_instance_picker(const EditorUiContext &a_context, EditorUiState &a_state)
{
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    if (!ImGui::BeginCombo("##InstanceSource", a_context.text("Copy as instance", "インスタンスとして複製")))
    {
        return;
    }
    ImGui::TextDisabled("%s", a_context.text("Replaces this draft. Changes to the source are not linked.",
                                             "編集中の内容を置き換えます。複製後は元の変更に追従しません。"));
    for (const auto &source : a_context.materialAssets)
    {
        if (source.source.utf8() == a_state.editingMaterial.utf8() || source.surface.graph.nodes.empty())
        {
            continue;
        }
        const EditorIdScope id(source.assetId.c_str());
        if (ImGui::Selectable(source.source.utf8().c_str()))
        {
            a_state.materialSurface = source.surface;
            a_state.baseColorTexture = source.baseColorTexture;
            a_state.materialBaseColor = source.baseColor;
            a_state.isEditingPbrMaterial = source.metallicRoughness.has_value();
            a_state.materialMetallicRoughness = source.metallicRoughness.value_or(MetallicRoughness{});
            a_state.metallicRoughnessTexture = source.metallicRoughnessTexture;
            a_state.materialAlphaOverride = effective_material_alpha(source);
            a_state.materialFunction = k_noMaterialInput;
            a_state.materialNodeOffsets = {};
        }
    }
    ImGui::EndCombo();
}

/// @brief インスタンスの上書きを個別に解除し、元のパラメーターの値に戻せるようにする
void draw_overrides(const EditorUiContext &a_context, MaterialGraph &a_graph)
{
    auto &items = a_graph.overrides;
    bool first = true;
    for (const auto &node : a_graph.nodes)
    {
        if (node.op != Parameter)
        {
            continue;
        }
        if (first)
        {
            ImGui::SeparatorText(a_context.text("Instance overrides", "インスタンスの上書き"));
            first = false;
        }
        const EditorIdScope id(node.name.c_str());
        auto item = std::ranges::find(items, node.name, &MaterialOverride::name);
        bool enabled = item != items.end();
        if (ImGui::Checkbox("##Override", &enabled))
        {
            if (!enabled)
            {
                items.erase(item);
            }
            else
            {
                items.push_back({node.name, node.value});
                item = items.end() - 1;
            }
        }
        ImGui::SameLine();
        if (enabled)
        {
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 15);
            ImGui::DragScalarN("##Value", ImGuiDataType_Float, item->value.data(), int(node.width), 0.01f);
            ImGui::SameLine();
        }
        ImGui::TextUnformatted(node.name.c_str());
    }
}

/// @brief 関数は引数を順に追加する。式の再帰呼び出しや関数内のインスタンス値を候補に出さない
void draw_add_node(const EditorUiContext &a_context, MaterialGraph &a_graph, std::vector<MaterialNode> &a_nodes,
                   bool a_isMain)
{
    const EditorDisabledScope full(a_nodes.size() >= k_maxMaterialInstructions);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
    if (!ImGui::BeginCombo("##AddMaterialNode", a_context.text("+ Node", "＋ ノード")))
    {
        return;
    }
    for (unsigned i = 0; i < k_operations.size(); ++i)
    {
        const auto op = static_cast<MaterialOperation>(i);
        if ((!a_isMain && (op == Parameter || op == FunctionCall)) || (a_isMain && op == FunctionInput))
        {
            continue;
        }
        if (op == FunctionCall)
        {
            for (unsigned j = 0; j < a_graph.functions.size(); ++j)
            {
                ImGui::PushID(int(j));
                if (ImGui::Selectable(("Call " + a_graph.functions[j].name).c_str()))
                {
                    auto &node = a_nodes.emplace_back();
                    node.op = op;
                    node.slot = j;
                }
                ImGui::PopID();
            }
            continue;
        }
        const auto arguments = op == FunctionInput ? std::ranges::count(a_nodes, FunctionInput, &MaterialNode::op) : 0;
        if (arguments < 3 && ImGui::Selectable(k_operations[i].label))
        {
            MaterialNode node;
            node.op = op;
            node.slot = static_cast<unsigned>(arguments);
            if (op == Parameter)
            {
                node.name = unique_name(a_graph, "Param");
            }
            a_nodes.push_back(std::move(node));
        }
    }
    ImGui::EndCombo();
}

/// @brief 別の関数で開始したドラッグを誤って接続しないよう、キャンバスと出力元を組にする
struct MaterialPin final
{
    ImGuiID canvas;
    unsigned source;
};

/// @brief 接続中のノードを番号と用途で表示し、遠くのピンも一覧から選べるようにする
void draw_input(const EditorUiContext &a_context, const std::vector<std::string> &a_labels, ImGuiID a_canvas,
                unsigned a_target, const char *a_label, std::uint32_t &a_source, float a_width)
{
    const auto *none = a_context.text("None", "なし");
    const auto *preview = a_source < a_labels.size() ? a_labels[a_source].c_str() : none;
    ImGui::SetNextItemWidth(a_width);
    if (ImGui::BeginCombo(a_label, preview))
    {
        if (ImGui::Selectable(none, a_source == k_noMaterialInput))
        {
            a_source = k_noMaterialInput;
        }
        for (unsigned i = 0; i < a_labels.size(); ++i)
        {
            if (i != a_target && ImGui::Selectable(a_labels[i].c_str(), i == a_source))
            {
                a_source = i;
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
    {
        a_source = k_noMaterialInput;
    }
    if (ImGui::BeginDragDropTarget())
    {
        if (const auto *payload = ImGui::AcceptDragDropPayload("CUE_MATERIAL_PIN"))
        {
            if (payload->DataSize == sizeof(MaterialPin))
            {
                MaterialPin pin{};
                std::memcpy(&pin, payload->Data, sizeof(pin));
                if (pin.canvas == a_canvas && pin.source < a_labels.size() && pin.source != a_target)
                {
                    a_source = pin.source;
                }
            }
        }
        ImGui::EndDragDropTarget();
    }
}

/// @brief 入力ノードには型幅と値、Texture と Channel には参照先の選択欄を表示する
void draw_properties(const EditorUiContext &a_context, EditorUiState &a_state, MaterialNode &a_node, float a_width)
{
    if (a_node.op == Constant || a_node.op == Parameter || a_node.op == FunctionInput)
    {
        const auto x = ImGui::GetCursorScreenPos().x;
        if (a_node.op == Parameter)
        {
            ImGui::SetNextItemWidth(a_width);
            edit_name(a_state.materialSurface.graph, a_node.name, true);
            ImGui::SetCursorScreenPos({x, ImGui::GetCursorScreenPos().y});
        }
        int type = static_cast<int>(a_node.width) - 1;
        constexpr std::array k_types{"Float", "Float2", "Float3", "Float4"};
        ImGui::SetNextItemWidth(a_width);
        if (ImGui::Combo("##Type", &type, k_types.data(), int(k_types.size())))
        {
            a_node.width = unsigned(type + 1);
        }
        if (a_node.op != FunctionInput)
        {
            ImGui::SetCursorScreenPos({x, ImGui::GetCursorScreenPos().y});
            ImGui::SetNextItemWidth(a_width);
            ImGui::DragScalarN("##Value", ImGuiDataType_Float, a_node.value.data(), int(a_node.width), 0.01f);
        }
    }
    if (a_node.op == Texture)
    {
        const auto maps = material_inputs(a_context, a_state);
        const auto x = ImGui::GetCursorScreenPos().x;
        ImGui::SetNextItemWidth(a_width);
        if (ImGui::BeginCombo("##TextureSlot", maps[a_node.slot].label))
        {
            for (unsigned i = 0; i < maps.size(); ++i)
            {
                if (ImGui::Selectable(maps[i].label, a_node.slot == i))
                {
                    a_node.slot = i;
                    if (i == 1)
                    {
                        a_state.isEditingPbrMaterial = true;
                    }
                }
            }
            ImGui::EndCombo();
        }
        // 同じスロットを共有するノードと上部のマップ欄は一つの参照を編集する
        const auto &slot = maps[a_node.slot];
        auto &texture = *slot.texture;
        const auto active = std::ranges::find(a_context.textures, texture.value_or(""), &TextureAsset::assetId);
        const auto label = active == a_context.textures.end() ? std::string(a_context.text("None", "なし"))
                                                              : active->source.filename();
        ImGui::SetCursorScreenPos({x, ImGui::GetCursorScreenPos().y});
        ImGui::SetNextItemWidth(a_width);
        if (ImGui::BeginCombo("##TextureAsset", label.c_str()))
        {
            if (ImGui::Selectable(a_context.text("None", "なし"), !texture))
            {
                texture.reset();
            }
            for (const auto &candidate : a_context.textures)
            {
                if (!candidate.isCube && candidate.colorSpace == slot.space &&
                    ImGui::Selectable(candidate.source.utf8().c_str(), texture == candidate.assetId))
                {
                    texture = candidate.assetId;
                    if (a_node.slot == 1)
                    {
                        a_state.isEditingPbrMaterial = true;
                    }
                }
            }
            ImGui::EndCombo();
        }
    }
    if (a_node.op == Channel)
    {
        constexpr std::array k_channels{"R / X", "G / Y", "B / Z", "A / W"};
        int channel = int(a_node.slot);
        ImGui::SetNextItemWidth(a_width);
        if (ImGui::Combo("##Channel", &channel, k_channels.data(), int(k_channels.size())))
        {
            a_node.slot = static_cast<unsigned>(channel);
        }
    }
}

/// @brief パラメーター名と呼出先、仮引数番号は接続先の選択にも表示する
std::string node_title(const MaterialGraph &a_graph, const MaterialNode &a_node)
{
    switch (a_node.op)
    {
    case Parameter:
        return a_node.name;
    case FunctionCall:
        return "Call " + a_graph.functions[a_node.slot].name;
    case FunctionInput:
        return std::string("Input ") + k_argumentLabels[a_node.slot];
    default:
        return k_operations[unsigned(a_node.op)].label;
    }
}

/// @brief 速度・中心・角度など、値の用途と単位を入力ピンで区別する
const char *input_label(MaterialOperation a_operation, unsigned a_index)
{
    constexpr std::array k_smooth{"Min", "Max", "Value"};
    constexpr std::array k_power{"Base", "Exp"};
    constexpr std::array k_pan{"UV", "Speed", "Time"};
    constexpr std::array k_rotate{"UV", "Pivot", "Rad"};
    constexpr std::array k_transform{"UV", "Scale", "Offset"};
    switch (a_operation)
    {
    case SmoothStep:
        return k_smooth[a_index];
    case Power:
        return k_power[a_index];
    case Panner:
        return k_pan[a_index];
    case Rotator:
        return k_rotate[a_index];
    case UVTransform:
        return k_transform[a_index];
    case Texture:
        return "UV";
    default:
        return a_operation == Lerp && a_index == 2 ? "T" : k_argumentLabels[a_index];
    }
}

/// @brief 位置を行の高さに対する相対値で保存し、フォントサイズが変わっても間隔を保つ
void draw_canvas(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<MaterialNode> &a_nodes)
{
    constexpr float k_width = 12.0f;
    constexpr float k_height = 4.5f;
    constexpr float k_step = 14.0f;
    const float unit = ImGui::GetFrameHeightWithSpacing();
    const float width = unit * k_width;
    const auto origin = ImGui::GetCursorScreenPos();
    auto *draw = ImGui::GetWindowDrawList();
    auto &graph = a_state.materialSurface.graph;
    const auto canvas = ImGui::GetID("##MaterialPins");
    const bool isMain = a_state.materialFunction == k_noMaterialInput;
    std::vector<ImVec2> positions;
    // 保存形式の従来 4 出力と Opacity を画面上では一つのパネルにまとめる
    std::array surface{graph.outputs[0], graph.outputs[1], graph.outputs[2], graph.outputs[3], graph.opacity};
    auto outputs = isMain ? std::span<std::uint32_t>(surface)
                          : std::span<std::uint32_t>(&graph.functions[a_state.materialFunction].output, 1);
    std::vector<std::string> labels;
    float right = 0.5f;
    float bottom = 7.5f;
    for (unsigned i = 0; i < a_nodes.size(); ++i)
    {
        const auto &node = a_nodes[i];
        const bool automatic = node.position == std::array<float, 2>{};
        const auto x = automatic ? 0.5f + k_step * (i / 2) : node.position[0];
        const auto y = automatic ? 0.5f + (k_height + 0.5f) * (i % 2) : node.position[1];
        right = (std::max)(right, x + k_step);
        bottom = (std::max)(bottom, y + k_height + 0.5f);
        positions.emplace_back(origin.x + unit * x, origin.y + unit * y);
        labels.push_back(std::to_string(i + 1) + "  " + node_title(graph, node));
    }
    const ImVec2 output{origin.x + unit * right, origin.y + unit * 0.5f};
    ImGui::Dummy({(right + k_width + 0.5f) * unit, bottom * unit});

    // 接続線はノードより先に描画して、重なった線で編集欄を隠さない
    const auto drawLinks = [&](const ImVec2 &a_at, std::span<const std::uint32_t> a_sources)
    {
        for (unsigned i = 0; i < a_sources.size(); ++i)
        {
            if (a_sources[i] < positions.size())
            {
                const auto p = positions[a_sources[i]];
                draw_graph_link({p.x + width, p.y + unit * 0.5f}, {a_at.x, a_at.y + unit * (1.5f + i)}, k_accent);
            }
        }
    };
    for (unsigned i = 0; i < a_nodes.size(); ++i)
    {
        drawLinks(positions[i], a_nodes[i].inputs);
    }
    drawLinks(output, outputs);
    std::uint32_t remove = k_noMaterialInput;
    for (unsigned i = 0; i < a_nodes.size(); ++i)
    {
        auto &node = a_nodes[i];
        const auto p = positions[i];
        ImGui::PushID(int(i));
        draw->AddRectFilled(p, {p.x + width, p.y + unit * k_height}, ImGui::GetColorU32(ImGuiCol_WindowBg), 5);
        draw->AddRect(p, {p.x + width, p.y + unit * k_height}, k_accent, 5);
        ImGui::SetCursorScreenPos({p.x + 5, p.y + 3});
        ImGui::InvisibleButton("##Move", {width - unit * 4, unit - 3});
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        {
            const auto delta = ImGui::GetIO().MouseDelta;
            node.position = {std::clamp((p.x - origin.x + delta.x) / unit, 0.25f, 256.0f),
                             std::clamp((p.y - origin.y + delta.y) / unit, 0.25f, 256.0f)};
        }
        draw->PushClipRect(p, {p.x + width - unit * 4, p.y + unit}, true);
        draw->AddText({p.x + 6, p.y + 4}, k_accent, labels[i].c_str());
        draw->PopClipRect();
        ImGui::SetCursorScreenPos({p.x + width - unit * 3.8f, p.y + 2});
        if (ImGui::SmallButton("X"))
        {
            remove = i;
        }
        ImGui::SetCursorScreenPos({p.x + width - unit * 2.2f, p.y + 2});
        ImGui::Button("OUT", {unit * 2, 0});
        if (ImGui::BeginDragDropSource())
        {
            const MaterialPin pin{canvas, i};
            ImGui::SetDragDropPayload("CUE_MATERIAL_PIN", &pin, sizeof(pin));
            ImGui::TextUnformatted(labels[i].c_str());
            ImGui::EndDragDropSource();
            draw_graph_link({p.x + width, p.y + unit * 0.5f}, ImGui::GetMousePos(), k_accent);
        }
        const auto inputs =
            node.op == FunctionCall
                ? unsigned(std::ranges::count(graph.functions[node.slot].nodes, FunctionInput, &MaterialNode::op))
                : k_operations[unsigned(node.op)].inputs;
        for (unsigned j = 0; j < inputs; ++j)
        {
            const auto *label = input_label(node.op, j);
            ImGui::SetCursorScreenPos({p.x + 6, p.y + unit * (1 + j) + 2});
            draw_input(a_context, labels, canvas, i, label, node.inputs[j], width - unit * 3.5f);
        }
        ImGui::SetCursorScreenPos({p.x + 6, p.y + unit * (1 + inputs) + 2});
        draw_properties(a_context, a_state, node, width - 12);
        ImGui::PopID();
    }

    draw->AddRect(output, {output.x + width, output.y + unit * (1.5f + outputs.size())}, k_outputColor, 5);
    draw->AddText({output.x + 6, output.y + 4}, k_outputColor,
                  isMain ? a_context.text("Surface", "表面出力") : a_context.text("Return", "戻り値"));
    for (unsigned i = 0; i < outputs.size(); ++i)
    {
        ImGui::SetCursorScreenPos({output.x + 6, output.y + unit * (1 + i) + 2});
        draw_input(a_context, labels, canvas, k_noMaterialInput, isMain ? k_outputLabels[i] : "Result", outputs[i],
                   width - unit * 5.5f);
    }
    if (isMain)
    {
        std::copy_n(surface.begin(), graph.outputs.size(), graph.outputs.begin());
        graph.opacity = surface.back();
    }
    if (remove != k_noMaterialInput)
    {
        remove_node(graph, a_state.materialFunction, remove);
    }
}
} // namespace

void draw_material_graph(const EditorUiContext &a_context, EditorUiState &a_state)
{
    auto &graph = a_state.materialSurface.graph;
    auto &active = a_state.materialFunction;
    const auto unit = ImGui::GetFrameHeightWithSpacing();
    draw_instance_picker(a_context, a_state);
    ImGui::SameLine();
    draw_function_picker(a_context, graph, active);
    const bool isMain = active == k_noMaterialInput;
    auto &nodes = isMain ? graph.nodes : graph.functions[active].nodes;
    draw_add_node(a_context, graph, nodes, isMain);
    ImGui::SameLine();
    if (ImGui::SmallButton(a_context.text("Arrange nodes", "ノードを整列")))
    {
        for (auto &node : nodes)
        {
            node.position = {};
        }
    }
    ImGui::SameLine();
    const auto compiled = compile_material_graph(graph);
    if (compiled.has_value())
    {
        ImGui::TextDisabled(a_context.text("Nodes %u / %u   GPU %u / %u", "ノード %u / %u   GPU %u / %u"),
                            unsigned(nodes.size()), k_maxMaterialInstructions, compiled.try_value()->count,
                            k_maxMaterialInstructions);
    }
    else
    {
        ImGui::TextDisabled("%u / %u", unsigned(nodes.size()), k_maxMaterialInstructions);
    }
    ImGui::TextDisabled("%s", a_context.text("Drag OUT to a list, or select a source. Right-click to disconnect.",
                                             "OUT を入力欄へドラッグするか一覧で選択。右クリックで切断。"));
    ImGui::PushID(isMain ? -1 : int(active));
    if (ImGui::BeginChild("##MaterialGraph",
                          {(std::min)(unit * 28, ImGui::GetMainViewport()->WorkSize.x * 0.85f), unit * 11.5f},
                          ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar))
    {
        draw_canvas(a_context, a_state, nodes);
    }
    ImGui::EndChild();
    ImGui::PopID();
    if (isMain)
    {
        draw_overrides(a_context, graph);
    }
    if (ImGui::CollapsingHeader(a_context.text("Texture routing###MapGraph", "マップの接続###MapGraph")))
    {
        draw_material_map_graph(a_context, a_state);
    }
}

bool validate_material_graph(const EditorUiContext &a_context, EditorUiState &a_state)
{
    const auto &graph = a_state.materialSurface.graph;
    if (graph.nodes.empty() && graph.functions.empty() && graph.overrides.empty())
    {
        return true;
    }
    const auto maps = material_inputs(a_context, a_state);
    std::array<bool, 7> assigned{};
    for (unsigned i = 0; i < maps.size(); ++i)
    {
        assigned[i] = maps[i].texture->has_value() && (i != 1 || a_state.isEditingPbrMaterial);
    }
    MaterialGraphDiagnostic error;
    if (compile_material_graph(graph, &error).has_value() &&
        validate_material_graph_maps(graph, assigned, &error).has_value())
    {
        return true;
    }
    std::string target = error.function < graph.functions.size() ? graph.functions[error.function].name
                                                                 : a_context.text("Surface", "表面出力");
    if (error.node != k_noMaterialInput)
    {
        target += " #" + std::to_string(error.node + 1);
    }
    ImGui::TextColored({1, 0.49f, 0.32f, 1}, "%s  %s", target.c_str(), error.message.c_str());
    if (error.message == "MaterialGraph.missing_input" || error.message == "MaterialGraph.function_output" ||
        error.message == "MaterialGraph.missing_output")
    {
        ImGui::TextUnformatted(
            a_context.text("Connect the missing input or output.", "未接続の入力または出力を接続してください。"));
    }
    else if (error.message == "MaterialGraph.missing_texture")
    {
        ImGui::TextUnformatted(
            a_context.text("Assign a 2D texture to the selected map.", "選択したマップに画像を指定してください。"));
    }
    else if (error.message == "MaterialGraph.cycle")
    {
        ImGui::TextUnformatted(a_context.text("Remove a link from the cycle.", "循環している接続を解除してください。"));
    }
    else if (error.message == "MaterialGraph.expanded_capacity" || error.message == "MaterialGraph.graph_capacity")
    {
        ImGui::Text(a_context.text("Maximum %u instructions after expanding functions.",
                                  "関数展開後の上限は %u 命令です。"), k_maxMaterialInstructions);
    }
    else if (error.message == "MaterialGraph.opacity_space")
    {
        ImGui::TextUnformatted(a_context.text("Use UV, time, textures and parameters for opacity.",
                                              "影と選択の輪郭を揃えるため、Opacity では位置・法線・Fresnel を使えません。"));
    }
    else if (error.message == "MaterialGraph.uv_type")
    {
        ImGui::TextUnformatted(a_context.text("UV, speed, pivot, scale and offset use 2 components. Time and radians use 1.",
                                              "UV・速度・中心・倍率・移動量は 2 成分、時刻と角度は 1 成分です。"));
    }
    else if (error.message == "MaterialGraph.output_type")
    {
        ImGui::TextUnformatted(a_context.text("RGB accepts 1, 3 or 4 components. Metallic, roughness and opacity require 1.",
                                              "色は 1・3・4 成分、金属・粗さ・不透明度は 1 成分を接続してください。"));
    }
    return false;
}
} // namespace cue

#include "EffectPanels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#include <Assets/EffectModule.h>

#include "EffectGraphUi.h"

namespace cue
{
namespace
{
/// @brief 単位と値域を各設定で共有し、手入力も範囲内に保つ
void field(const char *a_label, float &a_value, float a_min, float a_max, float a_step = 0.01f)
{
    ImGui::PushID(a_label);
    draw_inspector_field_label(a_label);
    ImGui::SetNextItemWidth(-1);
    ImGui::DragFloat("##Value", &a_value, a_step, a_min, a_max, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::PopID();
}

/// @brief 生成時の初期値と、寿命末端の倍率を分ける
void draw_particle_settings(const EditorUiContext &a_context, EffectEmitterDesc &a_emitter)
{
    auto &p = a_emitter.particles;
    if (a_emitter.renderMode == EffectRenderMode::Beam)
    {
        field(a_context.text("Beam length", "ビームの長さ"), p.beamLength, 0.001f, 10000);
    }
    if (a_emitter.renderMode == EffectRenderMode::Ring)
    {
        field(a_context.text("Radius", "半径"), p.ringRadius, 0.001f, 10000);
    }
    field(a_context.text("Glow", "発光強度"), p.emissive, 0, 1000);
    field(a_context.text("Edge softness", "縁のぼかし"), p.softness, 0, 1);
    if (ImGui::CollapsingHeader(a_context.text("Particle update###Motion", "粒子更新###Motion")))
    {
        field(a_context.text("Gravity", "重力"), p.gravity, -1000, 1000, 0.05f);
        field(a_context.text("Spread", "拡散"), p.spread, 0, 10);
        field(a_context.text("Variation", "ばらつき"), p.jitter, 0, 1);
        field(a_context.text("Spin (rad/s)", "回転 (rad/s)"), p.spin, -1000, 1000);
        ImGui::Checkbox(a_context.text("Floor collision", "床との衝突"), &p.collidesWithFloor);
        field(a_context.text("End size", "終了時の大きさ倍率"), p.endSize, 0, 100);
        field(a_context.text("End opacity", "終了時の不透明度倍率"), p.endOpacity, 0, 1);
        ImGui::ColorEdit3(a_context.text("End tint", "終了時の色倍率"), p.endTint.data());
    }
}

/// @brief 指定した段の実行順を保ったまま入力方式を切り替える
void prepare_source(EffectModule &a_module, EffectSource a_source)
{
    a_module.source = a_source;
    if (a_module.keys.empty() && (a_source == EffectSource::Curve || a_source == EffectSource::RandomCurves))
    {
        a_module.keys = {{0, a_module.value, a_module.upper}, {1, 0, 0}};
    }
    if (a_module.graph.empty() && a_source == EffectSource::Graph)
    {
        a_module.graph = {{EffectMath::Time}, {EffectMath::Number, 0, 0, 6.283185f},
                          {EffectMath::Multiply, 0, 1}, {EffectMath::Sine, 2},
                          {EffectMath::Number, 0, 0, 0.25f}, {EffectMath::Multiply, 3, 4},
                          {EffectMath::Number}, {EffectMath::Add, 5, 6}};
    }
}

/// @brief 値域をドラッグ開始時に固定し、端点を含む折れ線を編集する
void draw_curve(const EditorUiContext &a_context, EffectModule &a_module)
{
    const bool pair = a_module.source == EffectSource::RandomCurves;
    float low = 0;
    float high = 1;
    for (const auto &key : a_module.keys)
    {
        low = (std::min)(low, pair ? (std::min)(key.value, key.upper) : key.value);
        high = (std::max)(high, pair ? (std::max)(key.value, key.upper) : key.value);
    }
    const float margin = (high - low) * 0.12f;
    high += margin;
    low -= margin;
    const auto p = ImGui::GetCursorScreenPos();
    const float w = (std::max)(80.0f, ImGui::GetContentRegionAvail().x);
    const float h = 115;
    auto *draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(p, {p.x + w, p.y + h}, IM_COL32(22, 27, 35, 255), 4);
    for (int i = 1; i < 4; ++i)
    {
        const float x = p.x + w * i / 4;
        const float y = p.y + h * i / 4;
        draw->AddLine({x, p.y}, {x, p.y + h}, IM_COL32(52, 62, 75, 255));
        draw->AddLine({p.x, y}, {p.x + w, y}, IM_COL32(52, 62, 75, 255));
    }
    ImGui::InvisibleButton("##Curve", {w, h});
    auto *memory = ImGui::GetStateStorage();
    const auto selected = ImGui::GetID("key");
    const auto bottom = ImGui::GetID("low");
    const auto top = ImGui::GetID("high");
    const auto mouse = ImGui::GetIO().MousePos;
    if (ImGui::IsItemActivated())
    {
        memory->SetInt(selected, -1);
        memory->SetFloat(bottom, low);
        memory->SetFloat(top, high);
    }
    if (ImGui::IsItemActive())
    {
        low = memory->GetFloat(bottom, low);
        high = memory->GetFloat(top, high);
    }
    auto &keys = a_module.keys;
    for (int track = pair ? 1 : 0; track >= 0; --track)
    {
        const ImU32 color = track ? IM_COL32(248, 180, 64, 255) : IM_COL32(60, 205, 240, 255);
        ImVec2 last{};
        for (std::size_t i = 0; i < keys.size(); ++i)
        {
            auto &key = keys[i];
            float &value = track ? key.upper : key.value;
            ImVec2 pos{p.x + 5 + key.time * (w - 10), p.y + (high - value) * h / (high - low)};
            const int id = int(2 * i + track);
            if (ImGui::IsItemActivated() && std::abs(mouse.x - pos.x) < 8 && std::abs(mouse.y - pos.y) < 8)
            {
                memory->SetInt(selected, id);
            }
            if (ImGui::IsItemActive() && memory->GetInt(selected, -1) == id)
            {
                if (i && i + 1 < keys.size())
                {
                    const float left = keys[i - 1].time + 0.0001f;
                    const float right = keys[i + 1].time - 0.0001f;
                    if (left <= right)
                    {
                        key.time = std::clamp((mouse.x - p.x - 5) / (w - 10), left, right);
                    }
                }
                value = std::clamp(high - std::clamp((mouse.y - p.y) / h, 0.0f, 1.0f) * (high - low),
                                   -1.0e6f, 1.0e6f);
            }
            if (i > 0)
            {
                draw->AddLine(last, pos, color, 2);
            }
            draw->AddCircleFilled(pos, 4, color);
            last = pos;
        }
    }
    if (keys.size() < k_maxEffectKeys && ImGui::SmallButton(a_context.text("+ Key", "＋ キー")))
    {
        std::size_t gap = 1;
        for (std::size_t i = 2; i < keys.size(); ++i)
        {
            if (keys[i].time - keys[i - 1].time > keys[gap].time - keys[gap - 1].time)
            {
                gap = i;
            }
        }
        const auto &a = keys[gap - 1];
        const auto &b = keys[gap];
        const float t = (a.time + b.time) * 0.5f;
        if (a.time < t && t < b.time)
        {
            keys.insert(keys.begin() + gap, EffectKey{t, (a.value + b.value) * 0.5f, (a.upper + b.upper) * 0.5f});
        }
    }
    for (std::size_t i = 0; i < keys.size(); ++i)
    {
        ImGui::PushID(int(i));
        auto &key = keys[i];
        const float width = (std::max)(38.0f, (ImGui::GetContentRegionAvail().x - 52) / (pair ? 3 : 2));
        ImGui::SetNextItemWidth(width);
        const auto before = i ? keys[i - 1].time + 0.0001f : 0.0f;
        const auto after = i + 1 < keys.size() ? keys[i + 1].time - 0.0001f : 1.0f;
        if (before < after)
        {
            ImGui::DragFloat("##Time", &key.time, 0.002f, before, after, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        }
        else
        {
            ImGui::Text("%.3f", key.time);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(width);
        ImGui::DragFloat("##Low", &key.value, 0.01f, -1.0e6f, 1.0e6f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        if (pair)
        {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(width);
            ImGui::DragFloat("##High", &key.upper, 0.01f, -1.0e6f, 1.0e6f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        }
        ImGui::SameLine();
        const bool remove = keys.size() > 2 && ImGui::SmallButton("X");
        ImGui::PopID();
        if (remove)
        {
            keys.erase(keys.begin() + i);
            break;
        }
    }
}

/// @brief 計算順の前方からだけ接続し、操作中も循環や範囲外参照を作らない
void graph_panel(const EditorUiContext &a_context, EffectModule &a_module)
{
    constexpr std::array labels{"Value",      "Time",     "Age 0..1",
                                "Parameter",  "Random",   "Add",
                                "Subtract",   "Multiply", "Divide",
                                "Sin",        "Cos",      "Abs",
                                "Min",        "Max",      "Saturate",
                                "Smoothstep", "Noise",    "Float2",
                                "Float3",     "Float4",   "X",
                                "Y",          "Z",        "W",
                                "Append",     "A < B",    "Select (A ? B : C)"};
    static_assert(labels.size() == std::size_t(EffectMath::Count));
    auto &graph = a_module.graph;
    draw_effect_graph(a_context, a_module, labels);
    ImGui::TextWrapped("%s",
                       a_context.text("Drag OUT to a later A, B or C. Select uses A ? B : C.",
                                      "OUT を下の A・B・C にドラッグ。Select は A が真なら B、偽なら C を出力します"));
    if (ImGui::BeginChild("##Graph", {0, 344}, ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar))
    {
        auto *draw = ImGui::GetWindowDrawList();
        std::array<ImVec2, k_maxEffectExpressions> outputs{};
        const float unit = ImGui::GetFrameHeightWithSpacing();
        const float width = (std::max)(310.0f, ImGui::GetContentRegionAvail().x - 16);
        const float left = ImGui::GetCursorPosX();
        const auto coords = ImGui::GetCursorScreenPos();
        constexpr auto color = IM_COL32(76, 201, 213, 210);
        for (std::size_t i = 0; i < graph.size(); ++i)
        {
            auto &node = graph[i];
            ImGui::PushID(int(i));
            const auto origin = ImGui::GetCursorScreenPos();
            draw->AddRectFilled({origin.x + 24, origin.y}, {origin.x + width - 24, origin.y + 2 * unit + 10},
                                IM_COL32(32, 43, 57, 255), 5);
            draw->AddRectFilled({origin.x + 24, origin.y}, {origin.x + 27, origin.y + 2 * unit + 10}, color, 3);
            ImGui::SetCursorPosX(left + 31);
            ImGui::Text("%02u", unsigned(i + 1));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(width - 103);
            if (ImGui::BeginCombo("##Node", labels[std::size_t(node.op)]))
            {
                for (std::size_t op = 0; op < labels.size(); ++op)
                {
                    if (i == 0 && effect_input_count(EffectMath(op)))
                    {
                        continue;
                    }
                    if (ImGui::Selectable(labels[op], node.op == EffectMath(op)))
                    {
                        effect_graph_ui::change_op(a_module, i, EffectMath(op));
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SetCursorPosX(left + 31);
            const auto inputs = effect_input_count(node.op);
            const float room = width - 134;
            for (unsigned pin = 0; pin < inputs; ++pin)
            {
                auto &source = effect_graph_ui::pin(node, pin);
                char label[24];
                std::snprintf(label, sizeof(label), "%c  %02u###in%u", int('A' + pin), source + 1, pin);
                if (ImGui::Button(label, {room / float(inputs), 0}))
                {
                    effect_graph_ui::connect(a_module, unsigned(i), pin, source, true);
                }
                if (ImGui::BeginDragDropTarget())
                {
                    if (const auto *payload = ImGui::AcceptDragDropPayload("CUE_FX_FLOAT"))
                    {
                        if (payload->DataSize == sizeof(unsigned))
                        {
                            unsigned proposed = 0;
                            std::memcpy(&proposed, payload->Data, sizeof(proposed));
                            if (proposed < i)
                            {
                                effect_graph_ui::connect(a_module, unsigned(i), pin, proposed, false);
                            }
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
                auto point = ImGui::GetItemRectMin();
                point.x += 11;
                point.y += ImGui::GetFrameHeight();
                const float lane = coords.x + 4.0f + float((i * 3 + pin) % 5) * 3;
                const auto output = outputs[source];
                const float y = output.y + unit * 0.75f;
                const ImVec2 line[]{{output.x, output.y}, {output.x, y},          {lane, y},
                                    {lane, point.y + 4},  {point.x, point.y + 4}, point};
                for (int k = 0; k < 5; ++k)
                {
                    draw->AddLine(line[k], line[k + 1], pin ? IM_COL32(244, 173, 79, 184) : color, 1.4f);
                }
                ImGui::SameLine();
            }
            effect_graph_ui::draw_literal(node, room);
            ImGui::SetCursorPosX(left + width - 82);
            ImGui::Button("OUT", {50, 0});
            const auto out = ImGui::GetItemRectMax();
            outputs[i] = {out.x - 25, out.y};
            if (ImGui::BeginDragDropSource())
            {
                const unsigned id = unsigned(i);
                ImGui::SetDragDropPayload("CUE_FX_FLOAT", &id, sizeof(id));
                ImGui::Text("Float %u", id + 1);
                ImGui::EndDragDropSource();
            }
            ImGui::Dummy({width, 14});
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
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
}

constexpr std::array k_targets{
    "Size",         "Speed",          "Gravity",       "Spread",          "Drag",        "Noise",
    "Attractor",    "Emissive",       "Beam Length",   "Ring Radius",     "Spin",        "Red",
    "Green",        "Blue",           "Opacity",       "Position X",      "Position Y",  "Position Z",
    "Rotation X",   "Rotation Y",     "Rotation Z",    "Light Intensity", "Light Range", "Particle Size",
    "Particle Red", "Particle Green", "Particle Blue", "Particle Opacity"};
static_assert(k_targets.size() == std::size_t(EffectTarget::Count));

/// @brief 保存する番号と表示言語を切り離す
const char *stage_name(const EditorUiContext &a_context, EffectStage a_stage)
{
    switch (a_stage)
    {
    case EffectStage::EffectSpawn:
        return a_context.text("Effect Spawn", "エフェクト生成");
    case EffectStage::EffectUpdate:
        return a_context.text("Effect Update", "エフェクト更新");
    case EffectStage::EmitterSpawn:
        return a_context.text("Emitter Spawn", "エミッター生成");
    case EffectStage::EmitterUpdate:
        return a_context.text("Emitter Update", "エミッター更新");
    case EffectStage::ParticleSpawn:
        return a_context.text("Particle Spawn", "粒子生成");
    case EffectStage::ParticleUpdate:
        return a_context.text("Particle Update", "粒子更新");
    case EffectStage::ParticleDeath:
        return a_context.text("Particle Death", "粒子消滅");
    case EffectStage::Renderer:
        return a_context.text("Renderer", "描画");
    default:
        return a_context.text("Auto", "自動");
    }
}

/// @brief 現在のコンポーネントで有効な入力先だけをメニューに出す
bool supports_target(EffectTarget a_target, bool a_isEmitter)
{
    if (a_isEmitter)
    {
        return a_target != EffectTarget::Intensity && a_target != EffectTarget::Range;
    }
    return a_target >= EffectTarget::Red && a_target <= EffectTarget::Range && a_target != EffectTarget::Alpha;
}

/// @brief 同一グラフの別の出力先を上書きさせない
bool available_target(const EffectModule &a_module, EffectTarget a_target, std::size_t a_slot)
{
    const auto stage = a_slot == 0 && a_module.outputs.size() <= 1 ? a_module.stage : effect_stage(a_module);
    if (!supports_effect_stage(stage, a_target))
    {
        return false;
    }
    for (std::size_t i = 0; i < a_module.outputs.size(); ++i)
    {
        if (i != a_slot && a_module.outputs[i].target == a_target)
        {
            return false;
        }
    }
    return true;
}

/// @brief 末尾への暗黙接続を任意ノードの成分へ固定し、必要な出力先だけ追加する
void draw_outputs(const EditorUiContext &a_context, EffectModule &a_module, bool a_isEmitter)
{
    const auto widths = effect_graph_widths(a_module.graph);
    if (!widths || a_module.graph.empty())
    {
        return;
    }
    auto &outputs = a_module.outputs;
    ImGui::SeparatorText(a_context.text("Outputs", "グラフ出力"));
    if (outputs.empty())
    {
        ImGui::Text("%s  <  %02u.X", k_targets[unsigned(a_module.target)], unsigned(a_module.graph.size()));
        if (ImGui::SmallButton(a_context.text("Assign outputs", "出力を割り当てる")))
        {
            outputs.push_back({a_module.target, unsigned(a_module.graph.size() - 1), 0});
        }
        return;
    }
    constexpr std::array k_components{"X", "Y", "Z", "W"};
    for (std::size_t i = 0; i < outputs.size(); ++i)
    {
        ImGui::PushID(int(i));
        auto &output = outputs[i];
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##Destination", k_targets[unsigned(output.target)]))
        {
            for (std::size_t t = 0; t < k_targets.size(); ++t)
            {
                if (supports_target(EffectTarget(t), a_isEmitter) && available_target(a_module, EffectTarget(t), i) &&
                    ImGui::Selectable(k_targets[t], EffectTarget(t) == output.target))
                {
                    output.target = EffectTarget(t);
                    a_module.target = outputs.front().target;
                }
            }
            ImGui::EndCombo();
        }
        char label[48];
        std::snprintf(label, sizeof(label), "%02u  (float%u)", output.node + 1, (*widths)[output.node]);
        ImGui::SetNextItemWidth((std::max)(84.0f, ImGui::GetContentRegionAvail().x - 112.0f));
        if (ImGui::BeginCombo("##OutputNode", label))
        {
            for (unsigned n = 0; n < a_module.graph.size(); ++n)
            {
                std::snprintf(label, sizeof(label), "%02u  (float%u)", n + 1, (*widths)[n]);
                if (ImGui::Selectable(label, n == output.node))
                {
                    output.node = n;
                    output.component = (std::min)(output.component, (*widths)[n] - 1);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        int component = int(output.component);
        ImGui::SetNextItemWidth(58.0f);
        if (ImGui::Combo("##Component", &component, k_components.data(), int((*widths)[output.node])))
        {
            output.component = unsigned(component);
        }
        ImGui::SameLine();
        const bool remove = ImGui::SmallButton("X");
        ImGui::PopID();
        if (remove)
        {
            outputs.erase(outputs.begin() + i);
            if (!outputs.empty())
            {
                a_module.target = outputs.front().target;
            }
            return;
        }
    }
    if (ImGui::SmallButton(a_context.text("+ Output", "＋ 出力")))
    {
        ImGui::OpenPopup("##NewOutput");
    }
    if (ImGui::BeginPopup("##NewOutput"))
    {
        for (std::size_t t = 0; t < k_targets.size(); ++t)
        {
            if (supports_target(EffectTarget(t), a_isEmitter) &&
                available_target(a_module, EffectTarget(t), outputs.size()) && ImGui::Selectable(k_targets[t]))
            {
                const auto node = outputs.back().node;
                outputs.push_back({EffectTarget(t), node, (outputs.back().component + 1) % (*widths)[node]});
            }
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(a_context.text("Use last node", "末尾の X のみ")))
    {
        outputs.clear();
    }
}

/// @brief モジュールの入力と演算をその場で編集する
void module_fields(const EditorUiContext &a_context, EffectModule &a_module, bool a_isEmitter)
{
    draw_inspector_field_label(a_context.text("Stage", "実行段階"));
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##Stage", stage_name(a_context, a_module.stage)))
    {
        for (unsigned i = 0; i < unsigned(EffectStage::Count); ++i)
        {
            const auto stage = EffectStage(i);
            if (supports_effect_stage(stage, a_module.target) &&
                ImGui::Selectable(stage_name(a_context, stage), a_module.stage == stage))
            {
                a_module.stage = stage;
            }
        }
        ImGui::EndCombo();
    }
    draw_inspector_field_label(a_context.text("Target", "出力先"));
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##Target", k_targets[std::size_t(a_module.target)]))
    {
        for (std::size_t i = 0; i < k_targets.size(); ++i)
        {
            if (supports_target(EffectTarget(i), a_isEmitter) && available_target(a_module, EffectTarget(i), 0) &&
                ImGui::Selectable(k_targets[i], a_module.target == EffectTarget(i)))
            {
                a_module.target = EffectTarget(i);
                if (!a_module.outputs.empty())
                {
                    a_module.outputs.front().target = a_module.target;
                }
            }
        }
        ImGui::EndCombo();
    }
    const std::array ops{a_context.text("Set", "代入"), a_context.text("Add", "加算"),
                         a_context.text("Multiply", "乗算")};
    int op = static_cast<int>(a_module.operation);
    draw_inspector_field_label(a_context.text("Operation", "演算"));
    ImGui::SetNextItemWidth(-1);
    if (ImGui::Combo("##Operation", &op, ops.data(), int(ops.size())))
    {
        a_module.operation = EffectOperation(op);
    }
    const std::array sources{a_context.text("Constant", "固定値"),
                             a_context.text("Random range", "乱数"),
                             a_context.text("Curve", "カーブ"),
                             a_context.text("Parameter", "外部パラメーター"),
                             a_context.text("Module Graph", "モジュールグラフ"),
                             a_context.text("Between curves", "カーブ間の乱数")};
    int source = int(a_module.source);
    draw_inspector_field_label(a_context.text("Input", "入力"));
    ImGui::SetNextItemWidth(-1);
    if (ImGui::Combo("##Source", &source, sources.data(), int(sources.size())))
    {
        prepare_source(a_module, EffectSource(source));
    }
    if (a_module.source == EffectSource::Parameter || a_module.source == EffectSource::Graph)
    {
        std::array<char, 97> name{};
        a_module.parameter.copy(name.data(), name.size() - 1);
        draw_inspector_field_label(a_context.text("Parameter", "変数名"));
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputText("##Param", name.data(), name.size()))
        {
            a_module.parameter = name.data();
        }
        field(a_context.text("Default", "既定値"), a_module.value, -1.0e6f, 1.0e6f);
    }
    if (a_module.source == EffectSource::Graph)
    {
        graph_panel(a_context, a_module);
        draw_outputs(a_context, a_module, a_isEmitter);
    }
    else if (a_module.source == EffectSource::Curve || a_module.source == EffectSource::RandomCurves)
    {
        draw_curve(a_context, a_module);
    }
    else if (a_module.source != EffectSource::Parameter)
    {
        field(a_context.text("Value", "値"), a_module.value, -1.0e6f, 1.0e6f);
        if (a_module.source == EffectSource::Random)
        {
            field(a_context.text("To", "上限"), a_module.upper, -1.0e6f, 1.0e6f);
        }
    }
}

/// @brief スタックを複製して取り込む。読み込み失敗で編集中のモジュールを置換しない
void library_panel(const EditorUiContext &a_context, std::vector<EffectModule> &a_modules, bool a_emitter)
{
    auto *library = a_context.effectLibrary;
    if (!library || !library->save || !library->load ||
        !ImGui::TreeNode(a_context.text("Module library###Library", "モジュールライブラリ###Library")))
    {
        return;
    }
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##File", "EffectModules/<name>.cuefxmodule", library->name.data(), library->name.size());
    if (ImGui::Button(a_context.text("Export new", "新規書き出し")))
    {
        const auto result = library->save(library->name.data(), a_modules);
        library->message = result.has_value() ? a_context.text("Saved", "保存しました") : result.try_error()->operation;
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Append", "追加読込")))
    {
        auto loaded = library->load(library->name.data());
        if (!loaded.has_value())
        {
            library->message = loaded.try_error()->operation;
        }
        else if (a_modules.size() + loaded.try_value()->size() > k_maxEffectModules ||
                 !std::ranges::all_of(*loaded.try_value(),
                                      [a_emitter](const auto &a_m)
                                      {
                                          return supports_target(a_m.target, a_emitter) &&
                                                 std::ranges::all_of(
                                                     a_m.outputs, [a_emitter](const auto &a_output)
                                                     { return supports_target(a_output.target, a_emitter); });
                                      }))
        {
            library->message =
                a_context.text("Unsupported target or stack too large", "対象またはモジュール数が不正です");
        }
        else
        {
            a_modules.insert(a_modules.end(), loaded.try_value()->begin(), loaded.try_value()->end());
            library->message = a_context.text("Imported", "追加しました");
        }
    }
    if (!library->message.empty())
    {
        ImGui::TextWrapped("%s", library->message.c_str());
    }
    ImGui::TreePop();
}

/// @brief 実行時に渡す変数を含めず、各モジュールの既定値で生成した関数を確認する
void draw_graph_shader(const EditorUiContext &a_context, std::span<const EffectModule> a_stack)
{
    if (!ImGui::TreeNode(a_context.text("Particle HLSL###GeneratedHlsl", "粒子 HLSL###GeneratedHlsl")))
    {
        return;
    }
    auto source = generate_effect_hlsl(a_stack, {});
    if (!source.has_value())
    {
        ImGui::TextWrapped("%s", source.try_error()->operation.c_str());
    }
    else if (source.try_value()->empty())
    {
        ImGui::TextWrapped("%s", a_context.text("Add a particle graph to preview its HLSL.",
                                                "粒子のグラフを追加すると HLSL を確認できます"));
    }
    else
    {
        if (ImGui::Button(a_context.text("Copy HLSL", "HLSL をコピー")))
        {
            ImGui::SetClipboardText(source.try_value()->c_str());
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", a_context.text("Default parameters", "パラメーターは既定値"));
        if (ImGui::BeginChild("##Shader", {0, 300}, ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar))
        {
            ImGui::TextUnformatted(source.try_value()->c_str());
        }
        ImGui::EndChild();
    }
    ImGui::TreePop();
}

/// @brief 指定した段階で使える対象だけを提示する
void add_targets(std::vector<EffectModule> &a_stack, bool a_emitter, EffectStage a_stage)
{
    for (std::size_t i = 0; i < k_targets.size(); ++i)
    {
        const auto target = EffectTarget(i);
        if (supports_target(target, a_emitter) && supports_effect_stage(a_stage, target) &&
            ImGui::Selectable(k_targets[i]))
        {
            EffectModule module;
            module.stage = a_stage;
            module.target = target;
            if (target >= EffectTarget::ParticleSize &&
                (a_stage == EffectStage::Auto || a_stage == EffectStage::ParticleUpdate))
            {
                prepare_source(module, EffectSource::Curve);
            }
            else if (target == EffectTarget::Gravity || target == EffectTarget::Noise || target == EffectTarget::Spin ||
                     (target >= EffectTarget::PositionX && target <= EffectTarget::RotationZ))
            {
                module.operation = EffectOperation::Add;
            }
            a_stack.push_back(std::move(module));
        }
    }
}

/// @brief よく使う処理は初期状態で再生結果が分かるように用意する
void add_presets(const EditorUiContext &a_context, std::vector<EffectModule> &a_stack, bool a_emitter)
{
    EffectModule module;
    module.target = a_emitter ? EffectTarget::Emissive : EffectTarget::Intensity;
    if (ImGui::Selectable(a_context.text("Pulse graph", "明滅グラフ")))
    {
        prepare_source(module, EffectSource::Graph);
        a_stack.push_back(module);
    }
    if (ImGui::Selectable(a_context.text("Strength over time", "強度カーブ")))
    {
        prepare_source(module, EffectSource::Curve);
        a_stack.push_back(module);
    }
    if (ImGui::Selectable(a_context.text("Script strength", "スクリプトから強度を設定")))
    {
        module.source = EffectSource::Parameter;
        module.parameter = "Power";
        a_stack.push_back(module);
    }
    if (a_emitter && ImGui::Selectable(a_context.text("Particle tint graph", "粒子の色分岐グラフ")))
    {
        // 寿命の前後半で色を切り替え、同じ式の成分を四つの出力へ接続する例
        using Op = EffectMath;
        module.source = EffectSource::Graph;
        module.stage = EffectStage::ParticleUpdate;
        module.target = EffectTarget::ParticleRed;
        module.graph = {{Op::NormalizedAge},
                        {Op::Number, 0, 0, 0.5f},
                        {Op::Less, 0, 1},
                        {Op::Float4, 0, 0, 1, {0.7f, 0.3f, 1}},
                        {Op::Float4, 0, 0, 0.3f, {0.6f, 1, 0.5f}},
                        {Op::Select, 2, 3, 1, {}, 4}};
        module.outputs = {{EffectTarget::ParticleRed, 5, 0},
                          {EffectTarget::ParticleGreen, 5, 1},
                          {EffectTarget::ParticleBlue, 5, 2},
                          {EffectTarget::ParticleAlpha, 5, 3}};
        a_stack.push_back(std::move(module));
    }
    if (a_emitter && a_stack.size() + 4 <= k_maxEffectModules &&
        ImGui::Selectable(a_context.text("Color over life", "寿命グラデーション")))
    {
        for (int channel = 0; channel < 4; ++channel)
        {
            module.target = EffectTarget(unsigned(EffectTarget::ParticleRed) + channel);
            module.source = EffectSource::Curve;
            module.keys = {{0, 1}, {0.5f, channel == 2 ? 0.2f : 1.0f}, {1, channel == 0 ? 1.0f : 0.0f}};
            a_stack.push_back(module);
        }
    }
    ImGui::Separator();
    for (unsigned i = 1; i < unsigned(EffectStage::Count); ++i)
    {
        const auto stage = EffectStage(i);
        if ((a_emitter || supports_effect_stage(stage, EffectTarget::Intensity)) &&
            ImGui::BeginMenu(stage_name(a_context, stage)))
        {
            add_targets(a_stack, a_emitter, stage);
            ImGui::EndMenu();
        }
    }
    if (ImGui::BeginMenu(stage_name(a_context, EffectStage::Auto)))
    {
        add_targets(a_stack, a_emitter, EffectStage::Auto);
        ImGui::EndMenu();
    }
}
} // namespace

void draw_effect_modules(const EditorUiContext &a_context, EffectEmitterDesc &a_emitter)
{
    const bool emitter = a_emitter.node.kind == EffectNodeKind::Emitter;
    if (emitter)
    {
        draw_particle_settings(a_context, a_emitter);
    }
    auto &stack = a_emitter.modules;
    ImGui::SeparatorText(a_context.text("Module Stack", "モジュールスタック"));
    const auto order = effect_module_order(stack);
    for (std::size_t slot = 0; slot < stack.size(); ++slot)
    {
        const auto i = order[slot];
        auto &module = stack[i];
        const auto stage = effect_stage(module);
        const bool first = slot == 0 || effect_stage(stack[order[slot - 1]]) != stage;
        const bool last = slot + 1 == stack.size() || effect_stage(stack[order[slot + 1]]) != stage;
        if (first)
        {
            ImGui::SeparatorText(stage_name(a_context, stage));
        }
        ImGui::PushID(int(i));
        ImGui::Checkbox("##Enabled", &module.isEnabled);
        ImGui::SameLine();
        ImGui::BeginDisabled(first);
        const bool up = ImGui::SmallButton("^");
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(last);
        const bool down = ImGui::SmallButton("v");
        ImGui::EndDisabled();
        ImGui::SameLine();
        const bool remove = ImGui::SmallButton("X");
        ImGui::SameLine();
        const char *label = k_targets[std::size_t(module.target)];
        if (ImGui::TreeNodeEx("##Details", ImGuiTreeNodeFlags_SpanAvailWidth, "%s", label))
        {
            module_fields(a_context, module, emitter);
            ImGui::TreePop();
        }
        ImGui::PopID();
        if (remove)
        {
            stack.erase(stack.begin() + i);
            break;
        }
        if (up || down)
        {
            std::swap(stack[i], stack[order[up ? slot - 1 : slot + 1]]);
            break;
        }
    }
    if (stack.size() < k_maxEffectModules && ImGui::Button(a_context.text("+ Add Module", "＋ モジュールを追加")))
    {
        ImGui::OpenPopup("##AddModule");
    }
    if (ImGui::BeginPopup("##AddModule"))
    {
        if (stack.size() < k_maxEffectModules)
        {
            add_presets(a_context, stack, emitter);
        }
        ImGui::EndPopup();
    }
    library_panel(a_context, stack, emitter);
    if (emitter)
    {
        draw_graph_shader(a_context, stack);
    }
}
} // namespace cue

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include <imgui.h>

#include <Assets/EffectModule.h>

namespace cue::effect_graph_ui
{
/// @brief 選択ノードでは条件、真、偽の順に接続する
[[nodiscard]] inline std::uint32_t &pin(EffectExpression &a_node, unsigned a_slot)
{
    return a_slot == 0 ? a_node.left : a_slot == 1 ? a_node.right : a_node.third;
}

/// @brief 変更の波及先が型不一致になる場合は元のノードを保つ
[[nodiscard]] inline bool replace(EffectModule &a_module, std::size_t a_index, const EffectExpression &a_proposed)
{
    auto &node = a_module.graph[a_index];
    const auto original = node;
    node = a_proposed;
    if (is_valid_effect_modules(std::span(&a_module, 1)))
    {
        return true;
    }
    node = original;
    return false;
}

/// @brief 新しい演算と接続先をセットで切り替える。Select の条件にはスカラーが必要
inline void change_op(EffectModule &a_module, std::size_t a_index, EffectMath a_op)
{
    auto next = a_module.graph[a_index];
    if (next.op == a_op)
    {
        return;
    }
    next.op = a_op;
    next.left = a_index > 0 ? unsigned(a_index - 1) : 0;
    next.right = a_index > 1 ? unsigned(a_index - 2) : 0;
    next.third = a_index > 2 ? unsigned(a_index - 3) : 0;
    if (replace(a_module, a_index, next))
    {
        return;
    }
    // 既定の入力が合わない場合でも、適合する先行ノードがあれば操作を成立させる
    for (unsigned i = 0; i < a_index; ++i)
    {
        next.left = i;
        next.right = next.third = a_op == EffectMath::Select ? unsigned(a_index - 1) : i;
        if (replace(a_module, a_index, next))
        {
            return;
        }
    }
}

/// @brief クリック時は接続可能なものだけを順に選び、ドラッグ時は指定したノードだけを試す
inline void connect(EffectModule &a_module, unsigned a_index, unsigned a_slot, unsigned a_source, bool a_cycle)
{
    auto next = a_module.graph[a_index];
    for (unsigned i = 0; i < (a_cycle ? a_index : 1u); ++i)
    {
        pin(next, a_slot) = a_cycle ? (a_source + i + 1) % a_index : a_source;
        if (replace(a_module, a_index, next))
        {
            return;
        }
    }
}

/// @brief ベクトル定数は一度配列へコピーし、メンバー間にパディングがないという仮定を避ける
inline void draw_literal(EffectExpression &a_node, float a_width)
{
    const bool scalar = a_node.op == EffectMath::Number;
    if (!scalar && (a_node.op < EffectMath::Float2 || a_node.op > EffectMath::Float4))
    {
        return;
    }
    const int count = scalar ? 1 : 2 + int(a_node.op) - int(EffectMath::Float2);
    std::array values{a_node.value, a_node.yzw[0], a_node.yzw[1], a_node.yzw[2]};
    constexpr float k_low = -1.0e6f;
    constexpr float k_high = 1.0e6f;
    ImGui::SetNextItemWidth(a_width);
    if (ImGui::DragScalarN("##Value", ImGuiDataType_Float, values.data(), count, 0.01f, &k_low, &k_high, "%.3f",
                           ImGuiSliderFlags_AlwaysClamp))
    {
        a_node.value = values[0];
        a_node.yzw = {values[1], values[2], values[3]};
    }
    ImGui::SameLine();
}

/// @brief 明示出力が参照しているノードの削除は出力先を切り替えてから許可する
[[nodiscard]] inline bool removable(const EffectModule &a_module)
{
    if (a_module.graph.size() <= 1)
    {
        return false;
    }
    for (const auto &output : a_module.outputs)
    {
        if (output.node + 1 == a_module.graph.size())
        {
            return false;
        }
    }
    return true;
}
} // namespace cue::effect_graph_ui

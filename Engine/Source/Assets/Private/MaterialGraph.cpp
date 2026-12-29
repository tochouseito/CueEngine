#include <Assets/MaterialGraph.h>

#include <algorithm>
#include <cmath>
#include <new>
#include <span>
#include <string_view>
#include <utility>

#include <Foundation/Utf8.h>

namespace cue
{
namespace
{
using enum MaterialOperation;

/// @brief ファイル中の区切り文字と制御文字を除外する。表示名を HLSL の識別子には使わない
bool valid_name(std::string_view a_name)
{
    return !a_name.empty() && a_name.size() <= k_maxMaterialNameBytes && is_valid_utf8_text(a_name) &&
           a_name.find_first_of(",;=") == std::string_view::npos &&
           std::ranges::none_of(a_name, [](unsigned char a_character)
                                { return a_character <= 0x20 || a_character == 0x7f; });
}

/// @brief 未使用の成分を含めて、再保存できない浮動小数点数を拒否する
bool finite_values(std::span<const float> a_values)
{
    return std::ranges::all_of(a_values, [](float a_value) { return std::isfinite(a_value); });
}

struct Register final
{
    std::uint32_t index = 0;
    std::uint32_t width = 0;
};

// 関数の呼び出しごとにレジスターを割り当てる。共有する部分式は同一の呼び出し内で一度だけ生成する
struct Scope final
{
    const std::vector<MaterialNode> &nodes;
    std::uint32_t function = k_noMaterialInput;
    std::array<Register, 3> arguments{};
    std::array<Register, k_maxMaterialInstructions> registers{};
    std::array<bool, k_maxMaterialInstructions> visiting{};
};

struct Signature final
{
    std::array<Register, 3> arguments{};
    std::uint32_t count = 0;
};

class Compiler final
{
  public:
    /// @brief 変換中だけ入力と診断先を借用する
    Compiler(const MaterialGraph &a_graph, MaterialGraphDiagnostic &a_diagnostic)
        : m_graph(a_graph), m_diagnostic(a_diagnostic)
    {
    }

    /// @brief 編集時の孤立ノードも検証し、出力へ到達する命令だけを転送する
    bool build(MaterialProgram &a_program)
    {
        if (m_graph.nodes.size() > k_maxMaterialInstructions || m_graph.functions.size() > k_maxMaterialFunctions ||
            m_graph.overrides.size() > k_maxMaterialInstructions)
        {
            return fail("graph_capacity");
        }
        for (std::uint32_t i = 0; i < m_graph.functions.size(); ++i)
        {
            const auto &function = m_graph.functions[i];
            if (!valid_name(function.name) ||
                std::ranges::count(m_graph.functions, function.name, &MaterialFunction::name) != 1)
            {
                return fail("function_name", i);
            }
            if (!validate_function(i))
            {
                return false;
            }
        }
        for (const auto &entry : m_graph.overrides)
        {
            if (!finite_values(entry.value) || !valid_name(entry.name) ||
                std::ranges::count(m_graph.overrides, entry.name, &MaterialOverride::name) != 1 ||
                std::ranges::none_of(m_graph.nodes, [&](const MaterialNode &a_node)
                                     { return a_node.op == Parameter && a_node.name == entry.name; }))
            {
                return fail("instance_parameter");
            }
        }
        Scope check{m_graph.nodes};
        if (!validate_nodes(check))
        {
            return false;
        }
        Scope scope{m_graph.nodes};
        m_program = &a_program;
        // 影と選択で発光や表面色を再計算せずに済むよう、被覆率の依存だけを先に展開する
        if (m_graph.opacity != k_noMaterialInput)
        {
            m_isCoverage = true;
            if (!visit(scope, m_graph.opacity))
            {
                return false;
            }
            m_isCoverage = false;
            const auto result = scope.registers[m_graph.opacity];
            if (result.width != 1)
            {
                return fail("output_type", k_noMaterialInput, m_graph.opacity);
            }
            a_program.opacity = result.index;
        }
        for (std::uint32_t i = 0; i < m_graph.outputs.size(); ++i)
        {
            const auto root = m_graph.outputs[i];
            if (root == k_noMaterialInput)
            {
                continue;
            }
            if (!visit(scope, root))
            {
                return false;
            }
            const auto result = scope.registers[root];
            const bool isColor = i == 0 || i == 3;
            if (result.width != 1 && (!isColor || result.width < 3))
            {
                return fail("output_type", k_noMaterialInput, root);
            }
            a_program.outputs[i] = result.index;
        }
        if (a_program.count == 0 && !m_graph.nodes.empty())
        {
            return fail("missing_output");
        }
        if (a_program.count != 0)
        {
            // 命令の構造だけを識別する。値の異なるインスタンスは同じ Shader を使用する
            std::uint32_t id = 2166136261u;
            const auto mix = [&](std::uint32_t a_value) { id = (id ^ a_value) * 16777619u; };
            for (std::uint32_t i = 0; i < a_program.count; ++i)
            {
                const auto &instruction = a_program.instructions[i];
                mix(static_cast<std::uint32_t>(instruction.op));
                mix(instruction.a);
                mix(instruction.b);
                mix(instruction.c);
            }
            for (const auto output : a_program.outputs)
            {
                mix(output);
            }
            if (a_program.opacity != k_noMaterialInput)
            {
                mix(a_program.opacity);
            }
            a_program.graphId = id == 0 ? 1u : id;
        }
        return is_valid_material_program(a_program) || fail("invalid_program");
    }

  private:
    /// @brief 編集画面で式の位置を示せるように、最初の失敗箇所を保持する
    bool fail(const char *a_message, std::uint32_t a_function = k_noMaterialInput,
              std::uint32_t a_node = k_noMaterialInput)
    {
        m_diagnostic = {a_function, a_node, std::string("MaterialGraph.") + a_message};
        return false;
    }

    /// @brief 呼び出し前に仮引数の個数と型を確定し、未使用関数の循環や不正な出力も検出する
    bool validate_function(std::uint32_t a_index)
    {
        const auto &function = m_graph.functions[a_index];
        if (function.nodes.size() > k_maxMaterialInstructions || function.output >= function.nodes.size())
        {
            return fail("function_output", a_index);
        }
        auto &signature = m_signatures[a_index];
        for (std::uint32_t i = 0; i < function.nodes.size(); ++i)
        {
            const auto &node = function.nodes[i];
            if (node.op == FunctionInput)
            {
                if (node.slot >= 3 || node.width < 1 || node.width > 4 || signature.arguments[node.slot].width != 0)
                {
                    return fail("function_input", a_index, i);
                }
                signature.arguments[node.slot].width = node.width;
                ++signature.count;
            }
        }
        for (std::uint32_t i = 0; i < signature.count; ++i)
        {
            if (signature.arguments[i].width == 0)
            {
                return fail("argument_gap", a_index);
            }
        }
        Scope scope{function.nodes, a_index, signature.arguments};
        return validate_nodes(scope);
    }

    /// @brief 切断中のノードを含め、保存する式全体を検証する
    bool validate_nodes(Scope &a_scope)
    {
        for (std::uint32_t i = 0; i < a_scope.nodes.size(); ++i)
        {
            if (!visit(a_scope, i))
            {
                return false;
            }
        }
        return true;
    }

    /// @brief 入力を先に解決してから命令を発行し、後方参照を残さない
    bool visit(Scope &a_scope, std::uint32_t a_index)
    {
        const auto function = a_scope.function;
        const auto reject = [&](const char *a_message) { return fail(a_message, function, a_index); };
        if (a_index >= a_scope.nodes.size())
        {
            return reject("out_of_range");
        }
        auto &result = a_scope.registers[a_index];
        if (result.width != 0)
        {
            return true;
        }
        if (a_scope.visiting[a_index])
        {
            return reject("cycle");
        }
        a_scope.visiting[a_index] = true;
        const auto &node = a_scope.nodes[a_index];
        if (node.width < 1 || node.width > 4 || !finite_values(node.value) || !finite_values(node.position) ||
            (!node.name.empty() && !valid_name(node.name)))
        {
            return reject("invalid_node");
        }
        if (m_isCoverage && (node.op == WorldNormal || node.op == WorldPosition || node.op == Fresnel))
        {
            return reject("opacity_space");
        }
        std::uint32_t arity = 0;
        switch (node.op)
        {
        case FunctionCall:
            if (function != k_noMaterialInput || node.slot >= m_graph.functions.size())
            {
                return reject("invalid_function_call");
            }
            arity = m_signatures[node.slot].count;
            break;
        case Texture:
            arity = node.inputs[0] == k_noMaterialInput ? 0 : 1;
            break;
        case Saturate:
        case Sin:
        case OneMinus:
        case Abs:
        case Frac:
        case Channel:
            arity = 1;
            break;
        case Power:
        case Add:
        case Subtract:
        case Multiply:
        case Dot3:
            arity = 2;
            break;
        case SmoothStep:
        case Panner:
        case Rotator:
        case UVTransform:
        case Lerp:
            arity = 3;
            break;
        default:
            break;
        }
        std::array<Register, 3> args{};
        for (std::uint32_t i = 0; i < args.size(); ++i)
        {
            if (i >= arity)
            {
                if (node.inputs[i] != k_noMaterialInput)
                {
                    return reject("unexpected_input");
                }
                continue;
            }
            const auto source = node.inputs[i];
            if (source >= a_scope.nodes.size())
            {
                return reject("missing_input");
            }
            if (!visit(a_scope, source))
            {
                return false;
            }
            args[i] = a_scope.registers[source];
        }
        const auto &[a, b, c] = args;
        MaterialInstruction instruction{node.op, a.index, b.index, c.index};
        std::uint32_t width = 1;
        switch (node.op)
        {
        case Constant:
        case Parameter:
            width = node.width;
            instruction.op = Constant;
            instruction.value = node.value;
            if (node.op == Parameter)
            {
                if (function != k_noMaterialInput || !valid_name(node.name) ||
                    std::ranges::count_if(m_graph.nodes, [&](const MaterialNode &a_other)
                                          { return a_other.op == Parameter && a_other.name == node.name; }) != 1)
                {
                    return reject("parameter_name");
                }
                const auto entry = std::ranges::find(m_graph.overrides, node.name, &MaterialOverride::name);
                if (entry != m_graph.overrides.end())
                {
                    instruction.value = entry->value;
                }
            }
            if (width == 1)
            {
                instruction.value.fill(instruction.value[0]);
            }
            break;
        case Texture:
            if (node.slot >= 7 || (arity != 0 && a.width != 2))
            {
                return reject("texture_or_uv");
            }
            width = 4;
            instruction.a = node.slot;
            instruction.b = arity == 0 ? k_noMaterialInput : a.index;
            break;
        case UV:
            width = 2;
            break;
        case Time:
        case Fresnel:
            break;
        case WorldPosition:
        case WorldNormal:
            width = 3;
            break;
        case Power:
        case Add:
        case Subtract:
        case Multiply:
        case Lerp:
            // スカラーだけを各成分へ拡張する。色と UV のように幅の異なる演算は曖昧な変換を避ける
            if (a.width != b.width && a.width != 1 && b.width != 1)
            {
                return reject("operand_type");
            }
            width = (std::max)(a.width, b.width);
            if (node.op == Lerp && c.width != 1 && c.width != width)
            {
                return reject("lerp_type");
            }
            break;
        case SmoothStep:
            width = (std::max)({a.width, b.width, c.width});
            if ((a.width != 1 && a.width != width) || (b.width != 1 && b.width != width) ||
                (c.width != 1 && c.width != width))
            {
                return reject("operand_type");
            }
            break;
        case Panner:
        case Rotator:
        case UVTransform:
            if (a.width != 2 || b.width != 2 || c.width != (node.op == UVTransform ? 2u : 1u))
            {
                return reject("uv_type");
            }
            width = 2;
            break;
        case Saturate:
        case Sin:
        case OneMinus:
        case Abs:
        case Frac:
            width = a.width;
            break;
        case Dot3:
            if (a.width < 3 || b.width < 3)
            {
                return reject("dot_type");
            }
            break;
        case Channel:
            if (node.slot >= a.width)
            {
                return reject("channel_range");
            }
            instruction.b = node.slot;
            break;
        case FunctionInput:
            if (function == k_noMaterialInput || node.slot >= 3)
            {
                return reject("orphan_input");
            }
            result = a_scope.arguments[node.slot];
            return true;
        case FunctionCall:
        {
            const auto &definition = m_graph.functions[node.slot];
            for (std::uint32_t i = 0; i < arity; ++i)
            {
                if (args[i].width != m_signatures[node.slot].arguments[i].width)
                {
                    return reject("argument_type");
                }
            }
            Scope invocation{definition.nodes, node.slot, args};
            if (!visit(invocation, definition.output))
            {
                return false;
            }
            result = invocation.registers[definition.output];
            return true;
        }
        default:
            return reject("unknown_operation");
        }
        if (m_program)
        {
            if (m_program->count == k_maxMaterialInstructions)
            {
                return reject("expanded_capacity");
            }
            result.index = m_program->count++;
            m_program->instructions[result.index] = instruction;
            // Function 展開や未接続 Node の除外後に確定した命令位置を保存する
            if (node.op == Parameter)
            {
                m_program->parameters.push_back({node.name, width, result.index});
            }
        }
        result.width = width;
        return true;
    }

    const MaterialGraph &m_graph;
    MaterialGraphDiagnostic &m_diagnostic;
    MaterialProgram *m_program = nullptr;
    bool m_isCoverage = false;
    std::array<Signature, k_maxMaterialFunctions> m_signatures{};
};
} // namespace

Result<MaterialProgram> compile_material_graph(const MaterialGraph &a_graph, MaterialGraphDiagnostic *a_diagnostic)
{
    try
    {
        MaterialGraphDiagnostic fallback;
        auto &diagnostic = a_diagnostic ? *a_diagnostic : fallback;
        diagnostic = {};
        MaterialProgram program;
        Compiler compiler(a_graph, diagnostic);
        if (!compiler.build(program))
        {
            return Result<MaterialProgram>::failure({ErrorCategory::InvalidArgument, diagnostic.message});
        }
        return Result<MaterialProgram>::success(program);
    }
    catch (const std::bad_alloc &)
    {
        return Result<MaterialProgram>::failure({ErrorCategory::PlatformFailure, "MaterialGraph.allocation"});
    }
}

Result<void> validate_material_graph_maps(const MaterialGraph &a_graph, const std::array<bool, 7> &a_assigned,
                                          MaterialGraphDiagnostic *a_diagnostic)
{
    if (a_diagnostic)
    {
        *a_diagnostic = {};
    }
    const auto validate = [&](const std::vector<MaterialNode> &a_nodes, std::uint32_t a_function)
    {
        for (std::uint32_t i = 0; i < a_nodes.size(); ++i)
        {
            const auto &node = a_nodes[i];
            if (node.op == MaterialOperation::Texture && (node.slot >= a_assigned.size() || !a_assigned[node.slot]))
            {
                if (a_diagnostic)
                {
                    *a_diagnostic = {a_function, i, "MaterialGraph.missing_texture"};
                }
                return false;
            }
        }
        return true;
    };
    if (!validate(a_graph.nodes, k_noMaterialInput))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "MaterialGraph.missing_texture"});
    }
    for (std::uint32_t i = 0; i < a_graph.functions.size(); ++i)
    {
        if (!validate(a_graph.functions[i].nodes, i))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "MaterialGraph.missing_texture"});
        }
    }
    return Result<void>::success();
}
} // namespace cue

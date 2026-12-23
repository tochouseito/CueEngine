#include <Assets/EffectModule.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <new>
#include <string>

namespace cue
{
namespace
{
// 名前や式をファイルから直接挿入しない。演算子と型は検証済みの列挙値からのみ選ぶ
constexpr auto k_helpers = R"(
float cue_graph_random(uint s)
{
    s ^= s >> 16;
    s *= 0x7feb352du;
    s ^= s >> 15;
    s *= 0x846ca68bu;
    s ^= s >> 16;
    return float(s >> 8) / 16777215.0f;
}

float cue_graph_noise(float x, uint s)
{
    uint k = s + asuint(int(floor(x)));
    return lerp(cue_graph_random(k), cue_graph_random(k + 1u), smoothstep(0.0f, 1.0f, frac(x)));
}

float cue_graph_divide(float x, float y)
{
    return abs(y) < 1.0e-8f ? 0.0f : x / y;
}

float cue_graph_bounded(float v)
{
    return isfinite(v) ? clamp(v, -1.0e6f, 1.0e6f) : 0.0f;
}

void cue_effect_graph(float age, float lifetime, uint seed, inout float4 tint, inout float size)
{
)";

/// @brief 小数点表現やロケールによる差を避け、数字と固定記号だけで定数を出す
std::string literal(float a_value)
{
    return "asfloat(" + std::to_string(std::bit_cast<std::uint32_t>(a_value)) + "u)";
}

/// @brief ノードの値は一度だけ宣言し、分岐の数でソース長が膨らむことを防ぐ
std::string channel(unsigned a_index, unsigned a_component, unsigned a_width)
{
    return "n" + std::to_string(a_index) + (a_width == 1 ? "" : std::string(".") + "xyzw"[a_component]);
}

/// @brief スカラーの拡張とゼロ除算の保護は CPU 評価と同じ成分単位で行う
std::string expression(const EffectExpression &a_node, unsigned a_id, unsigned a_component,
                       std::span<const unsigned> a_widths)
{
    using Op = EffectMath;
    const auto inputs = effect_input_count(a_node.op);
    const auto component = [&](unsigned a_input) { return channel(a_input, a_component, a_widths[a_input]); };
    const std::string x = inputs > 0 ? component(a_node.left) : "";
    const std::string y = inputs > 1 ? component(a_node.right) : "";
    const auto seed = "moduleSeed + " + std::to_string(a_id) + "u";
    switch (a_node.op)
    {
    case Op::Number:
    case Op::Float2:
    case Op::Float3:
    case Op::Float4:
        return literal(a_component == 0 ? a_node.value : a_node.yzw[a_component - 1]);
    case Op::Time:
        return "moduleAge * lifetime";
    case Op::NormalizedAge:
        return "moduleAge";
    case Op::Parameter:
        return "moduleParameter";
    case Op::Random:
        return "cue_graph_random(" + seed + ")";
    case Op::Add:
        return x + " + " + y;
    case Op::Subtract:
        return x + " - " + y;
    case Op::Multiply:
        return x + " * " + y;
    case Op::Divide:
        return "cue_graph_divide(" + x + ", " + y + ")";
    case Op::Sine:
        return "sin(" + x + ")";
    case Op::Cosine:
        return "cos(" + x + ")";
    case Op::Abs:
        return "abs(" + x + ")";
    case Op::Min:
        return "min(" + x + ", " + y + ")";
    case Op::Max:
        return "max(" + x + ", " + y + ")";
    case Op::Saturate:
        return "saturate(" + x + ")";
    case Op::Smoothstep:
        return "smoothstep(0.0f, 1.0f, " + x + ")";
    case Op::Noise:
        return "cue_graph_noise(" + x + ", " + seed + ")";
    case Op::X:
    case Op::Y:
    case Op::Z:
    case Op::W:
        return channel(a_node.left, unsigned(a_node.op) - unsigned(Op::X), a_widths[a_node.left]);
    case Op::Append:
        return a_component < a_widths[a_node.left]
                   ? x
                   : channel(a_node.right, a_component - a_widths[a_node.left], a_widths[a_node.right]);
    case Op::Less:
        return x + " < " + y + " ? 1.0f : 0.0f";
    case Op::Select:
        return x + " != 0.0f ? " + y + " : " + component(a_node.third);
    default:
        return {};
    }
}

/// @brief グラフの前後に重なるカーブや乱数も同じコードで処理し、スタックの演算順を崩さない
void append_source(std::string &a_text, const EffectModule &a_module, std::span<const unsigned> a_widths)
{
    switch (a_module.source)
    {
    case EffectSource::Constant:
        a_text += "        float v = " + literal(a_module.value) + ";\n";
        break;
    case EffectSource::Parameter:
        a_text += "        float v = moduleParameter;\n";
        break;
    case EffectSource::Random:
        a_text += "        float v = lerp(" + literal(a_module.value) + ", " + literal(a_module.upper) +
                  ", cue_graph_random(moduleSeed));\n";
        break;
    case EffectSource::Curve:
    case EffectSource::RandomCurves:
    {
        const auto sample = [&](const EffectKey &a_key)
        {
            if (a_module.source == EffectSource::Curve)
            {
                return literal(a_key.value);
            }
            return "lerp(" + literal(a_key.value) + ", " + literal(a_key.upper) + ", cue_graph_random(moduleSeed))";
        };
        a_text += "        float v = " + sample(a_module.keys.front()) + ";\n";
        for (std::size_t i = 1; i < a_module.keys.size(); ++i)
        {
            const auto &left = a_module.keys[i - 1];
            const auto &right = a_module.keys[i];
            a_text += "        if (moduleAge > " + literal(left.time) + ")\n        {\n            v = lerp(" +
                      sample(left) + ", " + sample(right) + ", saturate((moduleAge - " + literal(left.time) + ") / " +
                      literal(right.time - left.time) + "));\n        }\n";
        }
        break;
    }
    case EffectSource::Graph:
        for (std::size_t i = 0; i < a_module.graph.size(); ++i)
        {
            const auto width = a_widths[i];
            const auto type = width == 1 ? "float" : "float" + std::to_string(width);
            a_text += "        " + type + " n" + std::to_string(i) + " = ";
            if (width > 1)
            {
                a_text += type + "(";
            }
            for (unsigned c = 0; c < width; ++c)
            {
                if (c)
                {
                    a_text += ", ";
                }
                a_text += "cue_graph_bounded(" + expression(a_module.graph[i], unsigned(i), c, a_widths) + ")";
            }
            a_text += width == 1 ? ";\n" : ");\n";
        }
        break;
    }
}

/// @brief 更新先は粒子の大きさと色のみ。書き込みのたびにシェーダーの有効範囲へ制限する
void append_outputs(std::string &a_text, const EffectModule &a_module, std::span<const unsigned> a_widths)
{
    for (std::size_t i = 0; i < effect_output_count(a_module); ++i)
    {
        const auto target = effect_output_target(a_module, i);
        const bool size = target == EffectTarget::ParticleSize;
        const auto field =
            size ? "size" : std::string("tint.") + "rgba"[unsigned(target) - unsigned(EffectTarget::ParticleRed)];
        std::string operand = "v";
        if (a_module.source == EffectSource::Graph)
        {
            const auto output = a_module.outputs.empty() ? EffectOutput{target, unsigned(a_module.graph.size() - 1), 0}
                                                         : a_module.outputs[i];
            operand = channel(output.node, output.component, a_widths[output.node]);
        }
        if (a_module.operation != EffectOperation::Set)
        {
            operand = field + (a_module.operation == EffectOperation::Add ? " + " : " * ") + operand;
        }
        a_text += "        " + field + " = clamp(" + operand + (size ? ", 0.0f, 100.0f);\n" : ", 0.0f, 1.0f);\n");
    }
}
} // namespace

Result<std::string> generate_effect_hlsl(std::span<const EffectModule> a_modules, EffectParameters a_parameters)
{
    if (!is_valid_effect_modules(a_modules))
    {
        return Result<std::string>::failure({ErrorCategory::InvalidArgument, "EffectModule.invalid_graph"});
    }
    if (!std::ranges::any_of(a_modules,
                             [](const auto &a_module)
                             {
                                 return a_module.isEnabled && a_module.target >= EffectTarget::ParticleSize &&
                                        a_module.source == EffectSource::Graph;
                             }))
    {
        return Result<std::string>::success({});
    }
    try
    {
        std::string text = k_helpers;
        const auto order = effect_module_order(a_modules);
        for (std::size_t i = 0; i < a_modules.size(); ++i)
        {
            const auto index = order[i];
            const auto &module = a_modules[index];
            if (!module.isEnabled || module.target < EffectTarget::ParticleSize)
            {
                continue;
            }
            float parameter = module.value;
            for (const auto &[name, value] : a_parameters)
            {
                if (!module.parameter.empty() && name == module.parameter)
                {
                    parameter = std::isfinite(value) ? std::clamp(value, -1.0e6f, 1.0e6f) : 0.0f;
                    break;
                }
            }
            const auto stage = effect_stage(module);
            text += stage == EffectStage::ParticleDeath ? "    if (age >= 1.0f)\n    {\n" : "    {\n";
            text += stage == EffectStage::ParticleSpawn ? "        float moduleAge = 0.0f;\n"
                                                        : "        float moduleAge = saturate(age);\n";
            text += "        uint moduleSeed = seed + " + std::to_string(unsigned(index + 1) * 0x9e3779b9u) + "u;\n";
            text += "        float moduleParameter = " + literal(parameter) + ";\n";
            const auto widths = effect_graph_widths(module.graph);
            append_source(text, module, *widths);
            append_outputs(text, module, *widths);
            text += "    }\n";
        }
        text += "}\n";
        return Result<std::string>::success(std::move(text));
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::string>::failure({ErrorCategory::PlatformFailure, "EffectModule.hlsl_allocation"});
    }
}
} // namespace cue

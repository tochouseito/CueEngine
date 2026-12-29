#include <Assets/MaterialGraph.h>

#include <new>
#include <utility>

namespace cue
{
namespace
{
/// @brief 検証済みの命令から定数と同じ添字のレジスターを参照する式を作る
std::string expression(const MaterialInstruction &a_op, std::uint32_t a_index)
{
    const auto reg = [](std::uint32_t a_id) { return "r" + std::to_string(a_id); };
    const auto a = reg(a_op.a);
    const auto b = reg(a_op.b);
    using enum MaterialOperation;
    switch (a_op.op)
    {
    case Constant:
        return "parameters[" + std::to_string(a_index) + "]";
    case Texture:
        return "maps[" + std::to_string(a_op.a) + "].Sample(surfaceSampler, " +
               (a_op.b == k_noMaterialInput ? "input.uv" : b + ".xy") + ")";
    case UV:
        return "float4(input.uv, 0, 0)";
    case Time:
        return "seconds.xxxx";
    case WorldPosition:
        return "float4(input.positionWS, 1)";
    case WorldNormal:
        return "float4(input.normalWS, 0)";
    case Add:
        return a + " + " + b;
    case Subtract:
        return a + " - " + b;
    case Multiply:
        return a + " * " + b;
    case Lerp:
        return "lerp(" + a + ", " + b + ", " + reg(a_op.c) + ")";
    case SmoothStep:
        return "graph_smooth(" + a + ", " + b + ", " + reg(a_op.c) + ")";
    case Power:
        return "graph_power(" + a + ", " + b + ")";
    case Panner:
        return "float4(" + a + ".xy + " + b + ".xy * " + reg(a_op.c) + ".x, 0, 0)";
    case Rotator:
        return "graph_rotate(" + a + ".xy, " + b + ".xy, " + reg(a_op.c) + ".x)";
    case UVTransform:
        return "float4(" + a + ".xy * " + b + ".xy + " + reg(a_op.c) + ".xy, 0, 0)";
    case Saturate:
        return "saturate(" + a + ")";
    case Sin:
        return "sin(" + a + ")";
    case OneMinus:
        return "1.0 - " + a;
    case Abs:
        return "abs(" + a + ")";
    case Frac:
        return "frac(" + a + ")";
    case Dot3:
        return "dot(" + a + ".xyz, " + b + ".xyz).xxxx";
    case Channel:
        return a + "." + std::string(4, "xyzw"[a_op.b]);
    case Fresnel:
        return "pow(1.0 - saturate(dot(input.normalWS, input.viewWS)), 5.0).xxxx";
    default:
        return {};
    }
}
} // namespace

Result<std::string> generate_material_hlsl(const MaterialGraph &a_graph)
{
    auto result = compile_material_graph(a_graph);
    if (!result.has_value())
    {
        return Result<std::string>::failure(*result.try_error());
    }
    try
    {
        const auto &program = *result.try_value();
        // 値はインスタンスごとに GPU 命令列から与える。コード生成では値と名前を埋め込まない
        std::string text = R"(Texture2D<float4> maps[7] : register(t0);
SamplerState surfaceSampler : register(s0);
cbuffer MaterialInputs : register(b0)
{
    float4 parameters[)" + std::to_string(k_maxMaterialInstructions) + R"(];
    float4 baseMetallic;
    float4 emissionRoughness;
    float seconds;
};
struct SurfaceInput
{
    float2 uv : TEXCOORD0;
    float3 positionWS : TEXCOORD1;
    float3 normalWS : TEXCOORD2;
    float3 viewWS : TEXCOORD3;
};
struct SurfaceOutput
{
    float4 baseMetallic : SV_Target0;
    float4 emissionRoughness : SV_Target1;
    float opacity : SV_Target2;
};
float4 graph_smooth(float4 lo, float4 hi, float4 x)
{
    float4 span = hi - lo;
    float4 t = saturate((x - lo) / select(span == 0, 1.0, span));
    return select(span == 0, step(lo, x), t * t * (3.0 - 2.0 * t));
}
float4 graph_power(float4 x, float4 exponent)
{
    return select(exponent == 0, 1.0, select(x <= 0, 0.0, pow(max(x, 1e-20), exponent)));
}
float4 graph_rotate(float2 uv, float2 pivot, float angle)
{
    float s, c;
    sincos(angle, s, c);
    float2 d = uv - pivot;
    return float4(pivot + float2(c * d.x - s * d.y, s * d.x + c * d.y), 0, 0);
}
SurfaceOutput ps_main(SurfaceInput input)
{
    SurfaceOutput surface;
    surface.baseMetallic = baseMetallic;
    surface.emissionRoughness = emissionRoughness;
    surface.opacity = 1.0;
)";
        for (std::uint32_t i = 0; i < program.count; ++i)
        {
            const auto expr = expression(program.instructions[i], i);
            if (expr.empty())
            {
                return Result<std::string>::failure({ErrorCategory::InvalidArgument, "MaterialGraph.hlsl_operation"});
            }
            const auto name = "r" + std::to_string(i);
            text += "    float4 " + name + " = " + expr + ";\n";
            text += "    if (!all(isfinite(" + name + "))) " + name + " = 0.0;\n";
        }
        constexpr std::array<const char *, 4> fields{"baseMetallic.rgb", "baseMetallic.a", "emissionRoughness.a",
                                                    "emissionRoughness.rgb"};
        for (std::uint32_t i = 0; i < program.outputs.size(); ++i)
        {
            if (program.outputs[i] != k_noMaterialInput)
            {
                const auto reg = "r" + std::to_string(program.outputs[i]);
                const auto value = i == 0 ? "saturate(" + reg + ".rgb)"
                                 : i == 3 ? "max(0.0, " + reg + ".rgb)"
                                          : "saturate(" + reg + ".x)";
                text += std::string("    surface.") + fields[i] + " = " + value + ";\n";
            }
        }
        if (program.opacity != k_noMaterialInput)
        {
            text += "    surface.opacity = saturate(r" + std::to_string(program.opacity) + ".x);\n";
        }
        text += "    return surface;\n}\n";
        return Result<std::string>::success(std::move(text));
    }
    catch (const std::bad_alloc &)
    {
        return Result<std::string>::failure({ErrorCategory::PlatformFailure, "MaterialGraph.allocation"});
    }
}
} // namespace cue

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <Assets/EffectAsset.h>
#include <Assets/EffectModule.h>
#include <RenderData/RenderScene.h>
#include <SceneRuntime/RenderSceneExtraction.h>

namespace
{
using namespace cue;

/// @brief 旧形式の入力が自動で時刻を切り替え、書き戻しても同じ文字列になることを確認する
bool legacy()
{
    constexpr auto k_stack = "1,0,2,4,1,1,1,0,0,1,1,0,0,1,";
    auto parsed = parse_effect_modules(k_stack);
    if (!parsed.has_value() || serialize_effect_modules(*parsed.try_value()) != k_stack)
    {
        return false;
    }
    auto modules = parsed.take_value();
    auto &module = modules.front();
    const EffectClock clock{12, 0.8f, 3, 0.2f, 8};
    if (effect_stage(module) != EffectStage::EmitterUpdate ||
        evaluate_effect_stage(module, clock, 0.25f, 1, {}) != 3.0f)
    {
        return false;
    }
    module.target = EffectTarget::ParticleAlpha;
    return effect_stage(module) == EffectStage::ParticleUpdate &&
           evaluate_effect_stage(module, clock, 0.25f, 1, {}) == 2.0f;
}

/// @brief 段の順序、同じ段内の順序とシーク時刻の解釈を検証する
bool stages()
{
    using Stage = EffectStage;
    const std::array stages{Stage::Renderer,      Stage::ParticleUpdate, Stage::EffectUpdate,
                            Stage::EmitterUpdate, Stage::EffectSpawn,    Stage::EmitterSpawn,
                            Stage::ParticleDeath, Stage::ParticleSpawn,  Stage::ParticleUpdate};
    const std::array expected{4u, 2u, 5u, 3u, 7u, 1u, 8u, 6u, 0u};
    const std::array times{3.0f, 2.0f, 12.0f, 3.0f, 0.0f, 0.0f, 8.0f, 0.0f, 2.0f};
    const EffectClock clock{12, 0.8f, 3, 0.2f, 8};
    std::vector<EffectModule> modules(stages.size());
    for (std::size_t i = 0; i < stages.size(); ++i)
    {
        auto &module = modules[i];
        module.stage = stages[i];
        module.target =
            supports_effect_stage(module.stage, EffectTarget::Size) ? EffectTarget::Size : EffectTarget::ParticleSize;
        module.source = EffectSource::Graph;
        module.graph = {{EffectMath::Time}};
        if (module.stage == Stage::ParticleDeath && evaluate_effect_stage(module, clock, 0.99f, 1, {}))
        {
            return false;
        }
        const float age = module.stage == Stage::ParticleDeath ? 1.0f : 0.25f;
        if (evaluate_effect_stage(module, clock, age, 1, {}) != times[i])
        {
            return false;
        }
    }
    const auto order = effect_module_order(modules);
    auto restored = parse_effect_modules(serialize_effect_modules(modules));
    if (!restored.has_value() || *restored.try_value() != modules ||
        !std::equal(expected.begin(), expected.end(), order.begin()))
    {
        return false;
    }
    modules.front().stage = Stage::ParticleUpdate;
    return !is_valid_effect_modules(modules);
}

/// @brief 成分抽出、スカラーの拡張、条件と複数出力を同じグラフで試す
EffectModule color_graph()
{
    using Op = EffectMath;
    using Target = EffectTarget;
    EffectModule graph;
    graph.target = Target::ParticleRed;
    graph.stage = EffectStage::ParticleUpdate;
    graph.source = EffectSource::Graph;
    graph.operation = EffectOperation::Set;
    graph.parameter = "T); discard; /*";
    graph.graph = {{Op::NormalizedAge},
                   {Op::Number, 0, 0, 0.5f},
                   {Op::Less, 0, 1},
                   {Op::Float2, 0, 0, 0.2f, {0.3f}},
                   {Op::Float2, 0, 0, 0.4f, {0.6f}},
                   {Op::Append, 3, 4},
                   {Op::Float4, 0, 0, 0.7f, {0.8f, 0.9f, 1.0f}},
                   {Op::Select, 2, 5, 1, {}, 6},
                   {Op::Parameter},
                   {Op::Multiply, 7, 8},
                   {Op::W, 9},
                   {Op::Float3, 0, 0, 0.2f, {0.3f, 0.4f}},
                   {Op::Z, 11},
                   {Op::Divide, 10, 12}};
    graph.outputs = {{Target::ParticleRed, 9, 0},
                     {Target::ParticleGreen, 9, 1},
                     {Target::ParticleBlue, 9, 2},
                     {Target::ParticleAlpha, 10},
                     {Target::ParticleSize, 13}};
    return graph;
}

/// @brief 不正な型・循環参照・書き込みの重複は CPU とシェーダーの両方で拒否する
bool invalid_inputs()
{
    const auto invalid = [](const EffectModule &a_module)
    {
        const std::span stack(&a_module, 1);
        return !is_valid_effect_modules(stack) && !generate_effect_hlsl(stack, {}).has_value() &&
               !parse_effect_modules(serialize_effect_modules(stack)).has_value();
    };
    auto graph = color_graph();
    graph.graph[7].third = 7;
    if (!invalid(graph))
    {
        return false;
    }
    graph = color_graph();
    graph.graph[6].op = EffectMath::Float3;
    if (!invalid(graph))
    {
        return false;
    }
    graph = color_graph();
    graph.outputs[1].target = graph.target;
    if (!invalid(graph))
    {
        return false;
    }
    graph = color_graph();
    graph.outputs[1].component = 4;
    if (!invalid(graph))
    {
        return false;
    }
    graph = color_graph();
    graph.graph[4].yzw[0] = std::numeric_limits<float>::infinity();
    return invalid(graph);
}

/// @brief 式を復元して異なる年齢で全出力を比較し、DXC に渡す本物の粒子関数を保存する
bool expressions(const char *a_path, const char *a_reference)
{
    auto graph = color_graph();
    std::vector<EffectModule> stack{graph};
    auto restored = parse_effect_modules(serialize_effect_modules(stack));
    if (!restored.has_value() || *restored.try_value() != stack || effect_output_count(graph) != 5)
    {
        return false;
    }
    const std::array<std::pair<std::string, float>, 1> parameters{{{graph.parameter, 0.5f}}};
    const std::array first{0.10f, 0.15f, 0.20f, 0.30f, 0.75f};
    const std::array last{0.35f, 0.40f, 0.45f, 0.50f, 1.25f};
    for (std::size_t i = 0; i < first.size(); ++i)
    {
        const auto early = evaluate_effect_stage(graph, {}, 0.25f, 1, parameters, i);
        const auto late = evaluate_effect_stage(graph, {}, 0.75f, 1, parameters, i);
        if (!early || !late || std::abs(*early - first[i]) > 1.0e-5f || std::abs(*late - last[i]) > 1.0e-5f)
        {
            return false;
        }
    }
    stack.front().isEnabled = false;
    auto empty = generate_effect_hlsl(stack, {});
    if (!empty.has_value() || !empty.try_value()->empty())
    {
        return false;
    }
    stack.front().isEnabled = true;
    EffectModule curve;
    curve.target = EffectTarget::ParticleAlpha;
    curve.source = EffectSource::RandomCurves;
    curve.keys = {{0, 1, 1}, {0.6f, 0.5f, 0.2f}, {1, 0, 0}};
    stack.push_back(curve);
    EffectModule noise;
    noise.target = EffectTarget::ParticleSize;
    noise.source = EffectSource::Graph;
    noise.graph = {{EffectMath::Random}, {EffectMath::Time}, {EffectMath::Add, 0, 1}, {EffectMath::Noise, 2}};
    noise.stage = EffectStage::ParticleDeath;
    stack.push_back(noise);
    auto result = generate_effect_hlsl(stack, parameters);
    if (!result.has_value())
    {
        return false;
    }
    const auto &source = *result.try_value();
    if (source.find(graph.parameter) != std::string::npos || source.find("float4 n7") == std::string::npos ||
        source.find("tint.g = clamp(n9.y") == std::string::npos || source.find("size = clamp(n13") == std::string::npos)
    {
        return false;
    }
    EffectEmitterDesc emitter;
    emitter.lifetime = 2;
    emitter.modules = stack;
    SceneRenderSnapshot snapshot;
    auto remaining = k_maxViewEffectParticles;
    constexpr std::uint32_t k_seed = 42;
    auto sampled =
        append_effect_snapshot(snapshot, remaining, std::span(&emitter, 1), {{}, 0.5, k_seed, parameters}, {});
    if (!sampled.has_value() || snapshot.effectEmitters.size() != 1)
    {
        return false;
    }
    const auto &table = snapshot.effectEmitters.front().lifetimeTable;
    if (table.size() != k_effectLutSize || std::abs(table.front()[0] - first.front()) > 1.0e-5f ||
        std::abs(table.back()[0] - last.front()) > 1.0e-5f)
    {
        return false;
    }
    if (!a_path || !a_reference)
    {
        return true;
    }
    std::ofstream expected(a_reference, std::ios::binary);
    const auto bytes = std::as_bytes(std::span(table));
    expected.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    expected.close();
    std::ofstream shader(a_path, std::ios::binary);
    shader << source << "\n#define SAMPLE_COUNT " << k_effectLutSize << "u\n#define EFFECT_SEED " << k_seed << R"(u
RWStructuredBuffer<float> result : register(u0);
[numthreads(64,1,1)]
void main(uint3 index : SV_DispatchThreadID)
{
    if (index.x >= SAMPLE_COUNT)
    {
        return;
    }
    float4 tint = 1;
    float size = 1;
    cue_effect_graph(float(index.x) / float(SAMPLE_COUNT - 1u), 2.0f, EFFECT_SEED, tint, size);
    result[5u * index.x + 0u] = tint.r;
    result[5u * index.x + 1u] = tint.g;
    result[5u * index.x + 2u] = tint.b;
    result[5u * index.x + 3u] = tint.a;
    result[5u * index.x + 4u] = size;
}
)";
    shader.close();
    return shader.good() && expected.good();
}
} // namespace

/// @brief 単独実行では CPU と生成文字列を検証し、CTest では追加で DXC 用入力を作る
int main(int a_argc, char **a_argv)
{
    if (!legacy() || !stages() || !invalid_inputs() ||
        !expressions(a_argc > 1 ? a_argv[1] : nullptr, a_argc > 2 ? a_argv[2] : nullptr))
    {
        std::cerr << "Effect module validation failed\n";
        return 1;
    }
    return 0;
}

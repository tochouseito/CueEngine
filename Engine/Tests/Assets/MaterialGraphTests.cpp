#include <Assets/AssetCatalog.h>

#include <cstdio>
#include <fstream>
#include <limits>
#include <string>

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "MaterialGraph test failed at %d: %s\n", __LINE__, #__VA_ARGS__);                       \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

using enum cue::MaterialOperation;

/// @brief 添字順と評価順が異なる式や、同一関数を異なる入力で二度呼ぶ式を用意する
cue::MaterialGraph make_graph()
{
    cue::MaterialGraph graph;
    cue::MaterialFunction function;
    function.name = "反転";
    function.nodes = {{FunctionInput}, {OneMinus}, {Saturate}};
    function.nodes[1].inputs[0] = 0;
    function.nodes[2].inputs[0] = 1;
    function.output = 2;
    graph.functions.push_back(function);
    graph.nodes = {{Multiply}, {Texture}, {UV}, {Parameter}, {Time}, {Sin}, {FunctionCall}, {FunctionCall},
                   {WorldPosition}, {WorldNormal}, {Dot3}, {Fresnel}, {Lerp}, {Channel}};
    graph.nodes[0].inputs[0] = 1;
    graph.nodes[0].inputs[1] = 3;
    graph.nodes[1].inputs[0] = 2;
    graph.nodes[3].name = "Tint";
    graph.nodes[3].width = 4;
    graph.nodes[3].value = {0.3f, 0.7f, 0.2f, 1.0f};
    graph.nodes[3].position = {-12.875f, 15.125f};
    graph.nodes[5].inputs[0] = 4;
    graph.nodes[6].inputs[0] = 5;
    graph.nodes[7].inputs[0] = 10;
    graph.nodes[10].inputs[0] = 8;
    graph.nodes[10].inputs[1] = 9;
    graph.nodes[12].inputs = {0, 6, 11};
    graph.nodes[13].inputs[0] = 1;
    graph.nodes[13].slot = 2;
    graph.outputs = {0, 13, 7, 12};
    return graph;
}

/// @brief コンパイルで問題のノードを特定でき、部分的な命令列が公開されないことを確認する
int test_diagnostics()
{
    cue::MaterialGraphDiagnostic diagnostic;
    auto graph = make_graph();
    graph.nodes[1].inputs[0] = 0;
    CHECK(!cue::compile_material_graph(graph, &diagnostic).has_value());
    CHECK(diagnostic.node == 0 && diagnostic.message == "MaterialGraph.cycle");
    graph = make_graph();
    graph.functions.front().nodes[1].inputs[0] = cue::k_noMaterialInput;
    CHECK(!cue::compile_material_graph(graph, &diagnostic).has_value());
    CHECK(diagnostic.function == 0 && diagnostic.node == 1 && diagnostic.message == "MaterialGraph.missing_input");
    graph = make_graph();
    graph.nodes[0].inputs[1] = 2;
    CHECK(!cue::compile_material_graph(graph, &diagnostic).has_value() && diagnostic.node == 0);
    graph = make_graph();
    graph.nodes[3].name = "a,invalid";
    CHECK(!cue::compile_material_graph(graph).has_value());
    graph = make_graph();
    graph.nodes[3].value[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!cue::compile_material_graph(graph).has_value());
    graph = make_graph();
    graph.functions[0].nodes[1].op = FunctionCall;
    CHECK(!cue::compile_material_graph(graph).has_value());
    graph = make_graph();
    graph.overrides.push_back({"Unknown", {1, 2, 3, 4}});
    CHECK(!cue::compile_material_graph(graph).has_value());
    graph = make_graph();
    // 同じ関数を二度呼ぶため、関数本体を 1 ノード増やすと 2 命令ずつ増える
    auto &function = graph.functions[0];
    const auto extend = [&]
    {
        function.nodes.push_back({Abs});
        function.nodes.back().inputs[0] = function.output++;
    };
    for (unsigned i = 16; i < cue::k_maxMaterialInstructions; i += 2)
    {
        extend();
    }
    const auto full = cue::compile_material_graph(graph);
    CHECK(full.has_value() && full.try_value()->count == cue::k_maxMaterialInstructions);
    extend();
    CHECK(!cue::compile_material_graph(graph, &diagnostic).has_value() &&
          diagnostic.message == "MaterialGraph.expanded_capacity");
    graph = make_graph();
    CHECK(!cue::validate_material_graph_maps(graph, {}, &diagnostic).has_value() && diagnostic.node == 1);
    CHECK(cue::validate_material_graph_maps(graph, {true}, &diagnostic).has_value() && diagnostic.message.empty());
    return 0;
}

/// @brief 変換したマスクの Alpha を読み、独立した発光出力と同じファイルで往復する
int test_mask_graph()
{
    cue::MaterialAsset material;
    material.assetId = "d35cc395-7476-480e-9f8b-914fecebf70f";
    material.baseColorTexture = "67dc366c-de02-4f19-820e-e929fba54a0f";
    auto &graph = material.surface.graph;
    graph = make_graph();
    auto &nodes = graph.nodes;
    nodes.push_back({Constant});
    nodes.back().width = 2;
    nodes.back().value = {0.5f, 0.5f, 0, 0};
    nodes.push_back({UVTransform, {2, 14, 14}});
    nodes.push_back({Panner, {15, 14, 4}});
    nodes.push_back({Rotator, {16, 14, 4}});
    nodes[1].inputs[0] = 17;
    nodes.push_back({Constant});
    nodes.push_back({Constant});
    nodes.back().value[0] = 1.0f;
    nodes.push_back({SmoothStep, {18, 19, 13}});
    nodes.push_back({Power});
    nodes.back().inputs[0] = 20;
    nodes.back().inputs[1] = 19;
    graph.opacity = 21;
    const auto program = cue::compile_material_graph(graph);
    CHECK(program.has_value() && program.try_value()->count > 16);
    CHECK(program.try_value()->instructions[program.try_value()->opacity].op == Power);
    CHECK(program.try_value()->outputs[3] > program.try_value()->opacity);
    auto text = cue::serialize_material_asset(material);
    const auto saved = cue::parse_material_asset(text);
    CHECK(saved.has_value() && saved.try_value()->surface.graph == graph);
    CHECK(text.ends_with(",opacity,21\n"));
    CHECK(!cue::parse_material_asset(text.substr(0, text.size() - 3) + "99\n").has_value());
    const auto shader = cue::generate_material_hlsl(graph);
    CHECK(shader.has_value() && shader.try_value()->find("surface.opacity = saturate(r") != std::string::npos);
    cue::MaterialGraphDiagnostic diagnostic;
    nodes[17].inputs[2] = 14;
    CHECK(!cue::compile_material_graph(graph, &diagnostic).has_value() && diagnostic.message == "MaterialGraph.uv_type");
    nodes[17].inputs[2] = 4;
    graph.opacity = 11;
    CHECK(!cue::compile_material_graph(graph, &diagnostic).has_value() &&
          diagnostic.message == "MaterialGraph.opacity_space");
    graph.opacity = 1;
    CHECK(!cue::compile_material_graph(graph, &diagnostic).has_value() &&
          diagnostic.message == "MaterialGraph.output_type");
    return 0;
}

/// @brief 不正な GPU 参照や編集用命令の混入を直接検出する
int test_program_validation()
{
    cue::MaterialProgram program;
    CHECK(cue::is_valid_material_program(program));
    program.count = 1;
    program.outputs[0] = 0;
    CHECK(cue::is_valid_material_program(program));
    for (const auto op : {Add, Channel, Lerp, FunctionInput, FunctionCall, Parameter, Texture})
    {
        program.instructions[0].op = op;
        CHECK(!cue::is_valid_material_program(program));
    }
    program.instructions[0] = {Texture, 6, cue::k_noMaterialInput};
    CHECK(cue::is_valid_material_program(program));
    program.instructions[0].a = 7;
    CHECK(!cue::is_valid_material_program(program));
    program.instructions[0] = {};
    program.outputs[0] = 1;
    CHECK(!cue::is_valid_material_program(program));
    program.count = cue::k_maxMaterialInstructions + 1;
    CHECK(!cue::is_valid_material_program(program));
    return 0;
}
} // namespace

/// @brief パラメーター差で式を共有し、保存した関数とインスタンスから同じ描画命令を復元する
int main(int a_argc, char **a_argv)
{
    CHECK(test_diagnostics() == 0 && test_program_validation() == 0 && test_mask_graph() == 0);
    cue::MaterialAsset material;
    material.assetId = "d35cc395-7476-480e-9f8b-914fecebf70f";
    CHECK(cue::material_asset_format_version(material) == 1);
    auto &graph = material.surface.graph;
    graph = make_graph();
    const auto base = cue::compile_material_graph(graph);
    CHECK(base.has_value() && base.try_value()->count == 16 && cue::is_valid_material_program(*base.try_value()));
    // 展開後の命令位置は編集時の Node 番号に依存しない
    CHECK(base.try_value()->parameters.size() == 1);
    const auto &binding = base.try_value()->parameters.front();
    CHECK(binding.name == "Tint" && binding.width == 4 &&
          base.try_value()->instructions[binding.instruction].value == graph.nodes[3].value);
    auto broken = *base.try_value();
    broken.parameters.front().instruction = broken.count;
    CHECK(!cue::is_valid_material_program(broken));
    const auto code = cue::generate_material_hlsl(graph);
    CHECK(code.has_value() && code.try_value()->find("Tint") == std::string::npos);
    graph.overrides.push_back({"Tint", {0.4f, 0.9f, 0.0f, 1.0f}});
    const auto instance = cue::compile_material_graph(graph);
    const auto instanceCode = cue::generate_material_hlsl(graph);
    CHECK(instance.has_value() && base.try_value()->graphId == instance.try_value()->graphId &&
          base.try_value()->instructions != instance.try_value()->instructions);
    CHECK(instanceCode.has_value() && *instanceCode.try_value() == *code.try_value());
    CHECK(!cue::parse_material_asset(cue::serialize_material_asset(material)).has_value());
    material.baseColorTexture = "67dc366c-de02-4f19-820e-e929fba54a0f";
    const auto text = cue::serialize_material_asset(material);
    const auto reloaded = cue::parse_material_asset(text);
    CHECK(text.find(",opacity,") == std::string::npos);
    CHECK(text.starts_with("version=7\n") && reloaded.has_value() && reloaded.try_value()->surface.graph == graph);
    const auto program = cue::compile_material_graph(reloaded.try_value()->surface.graph);
    CHECK(program.has_value() && *program.try_value() == *instance.try_value());
    CHECK(!cue::parse_material_asset(text.substr(0, text.size() - 1) + ",").has_value());
    CHECK(!cue::parse_material_asset(text.substr(0, text.find("graph="))).has_value());
    CHECK(!cue::parse_material_asset("version=6" + text.substr(9)).has_value());
    if (a_argc >= 2)
    {
        std::ofstream output(a_argv[1], std::ios::binary);
        output << *code.try_value();
        output.close();
        CHECK(output.good());
    }
    if (a_argc == 4)
    {
        // Cook 試験は外部画像を要求しないよう、同じ演算の入力だけを定数へ置換する
        graph.nodes[1] = {Constant};
        graph.nodes[1].width = 4;
        graph.nodes[1].value = {1, 1, 1, 1};
        material.baseColorTexture.reset();
        std::ofstream first(a_argv[2], std::ios::binary);
        first << cue::serialize_material_asset(material);
        first.close();
        CHECK(first.good());
        material.assetId = "7248a69e-ced0-4d74-9195-ee0ded44ec95";
        graph.overrides.clear();
        std::ofstream second(a_argv[3], std::ios::binary);
        second << cue::serialize_material_asset(material);
        second.close();
        CHECK(second.good());
    }
    return 0;
}

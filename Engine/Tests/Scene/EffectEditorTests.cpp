#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/EffectAsset.h>
#include <SceneRuntime/RenderSceneExtraction.h>

namespace
{
using namespace cue;

bool near(float a_value, float a_expected)
{
    return std::abs(a_value - a_expected) < 0.0001f;
}

/// @brief 包含するシーンの姿勢、親の遅延、子を先に並べた場合、プレビュー専用の表示制御を確認する
bool beam(const char *a_path)
{
    std::ifstream file(a_path, std::ios::binary);
    const std::string text(std::istreambuf_iterator<char>{file}, {});
    auto parsed = parse_effect_asset(text);
    if (!parsed.has_value())
    {
        return false;
    }
    auto effect = parsed.take_value();
    auto restored = parse_effect_asset(serialize_effect_asset(effect));
    auto &nodes = effect.emitters;
    if (!restored.has_value() || restored.try_value()->emitters != nodes || nodes.size() != 8)
    {
        return false;
    }

    EffectSampleInput input;
    input.pose.position.x = 3;
    input.age = 0.15;
    input.seed = 54;
    SceneRenderSnapshot scene;
    const auto sample = [&]
    {
        scene.effectEmitters.clear();
        scene.pointLights.clear();
        auto remaining = k_maxViewEffectParticles;
        return append_effect_snapshot(scene, remaining, nodes, input, {}).has_value();
    };
    if (!sample() || scene.effectEmitters.size() != 5 || scene.pointLights.size() != 2)
    {
        return false;
    }
    const auto first = scene.effectEmitters.front();
    std::string_view name;
    unsigned inputs = 0;
    const auto visited = visit_effect_inputs(nodes, {}, [&](const EffectModule &a_module)
    {
        ++inputs;
        name = a_module.parameter;
    });
    if (!visited.has_value() || inputs != 1 || name != "Power" ||
        !near(scene.effectEmitters[1].particles.emissive, 2.0f))
    {
        return false;
    }
    const std::array<std::pair<std::string, float>, 1> parameters{{{"Power", 2.0f}}};
    input.parameters = parameters;
    if (!sample() || scene.effectEmitters.size() != 5 || !near(scene.effectEmitters[1].particles.emissive, 4.0f))
    {
        return false;
    }
    input.parameters = {};
    if (first.renderMode != EffectRenderMode::Beam || !near(first.direction.x, 1) ||
        !near(first.origin.x, 1) || !near(first.origin.y, 0.9f) || !near(first.particles.beamLength, 4) ||
        !near(scene.pointLights.front().position.x, 5) ||
        !near(first.size, nodes[1].size * (1.0f + 0.11f * std::sin(0.15f * 9.0f))))
    {
        return false;
    }
    input.age = 1.25;
    if (!sample() || scene.effectEmitters.empty() || near(first.size, scene.effectEmitters[0].size))
    {
        return false;
    }
    input.age = 0.15;
    input.soloNode = 2;
    std::rotate(nodes.begin(), nodes.begin() + 1, nodes.end());
    if (!sample() || scene.effectEmitters.size() != 1 || !scene.pointLights.empty() ||
        first.seed != scene.effectEmitters.front().seed || first.size != scene.effectEmitters.front().size)
    {
        return false;
    }
    const std::array<std::uint32_t, 1> hidden{1};
    input.hiddenNodes = hidden;
    if (!sample() || !scene.effectEmitters.empty())
    {
        return false;
    }
    input.hiddenNodes = {};
    input.soloNode = 1;
    nodes.back().playback.startDelay = 0.5f;
    if (!sample() || !scene.effectEmitters.empty() || !scene.pointLights.empty())
    {
        return false;
    }
    input.age += 0.5;
    return sample() && scene.effectEmitters.size() == 5 && scene.pointLights.size() == 2 &&
           near(first.size, scene.effectEmitters.front().size);
}

/// @brief 保存後の親遅延と全体カーブを同じ終端で評価し、シーク後に巻き戻しても同じ値を得る
bool timeline()
{
    EffectAsset asset;
    asset.assetId = "645b9e58-c43a-4758-a3e0-c2d95c8a5007";
    asset.emitters.resize(2);
    auto &group = asset.emitters[1];
    group.node.kind = EffectNodeKind::Group;
    group.node.id = 1;
    group.lifetime = 30.0f;
    auto &child = asset.emitters[0];
    child.node.parentId = 1;
    child.node.id = 2;
    child.lifetime = 4.0f;
    auto &curve = child.modules.emplace_back();
    curve.stage = EffectStage::EffectUpdate;
    curve.operation = EffectOperation::Set;
    curve.source = EffectSource::Curve;
    curve.keys = {{0, 1}, {1, 3}};
    for (const float delay : {0.0f, 2.0f})
    {
        group.playback.startDelay = delay;
        const auto saved = parse_effect_asset(serialize_effect_asset(asset));
        if (!saved.has_value())
        {
            return false;
        }
        const auto &nodes = saved.try_value()->emitters;
        const auto range = effect_timeline(nodes);
        if (!near(range.end, delay + 4.0f) || range.hasLoop)
        {
            return false;
        }
        for (const float time : {3.0f, 3.5f, delay + 4.0f, 3.0f})
        {
            SceneRenderSnapshot scene;
            auto remaining = k_maxViewEffectParticles;
            const auto result = append_effect_snapshot(scene, remaining, nodes, {{}, time}, {});
            if (!result.has_value() || scene.effectEmitters.size() != (time >= range.end ? 0u : 1u))
            {
                return false;
            }
            if (time < range.end && !near(scene.effectEmitters[0].size, 1.0f + 2.0f * time / range.end))
            {
                return false;
            }
        }
    }
    // Loop する Emitter は最初の放出周期、Light は寿命までを全体カーブの基準にする
    child.playback = {0.25f, 0.5f, 0, true};
    const auto emitterLoop = effect_timeline(asset.emitters);
    child.node.kind = EffectNodeKind::PointLight;
    const auto lightLoop = effect_timeline(asset.emitters);
    return emitterLoop.hasLoop && near(emitterLoop.end, 2.75f) && lightLoop.hasLoop && near(lightLoop.end, 6.25f);
}

/// @brief 代入・加算・乗算の順序、スクリプト入力と粒子の補間値、循環式・入力先の範囲を確認する
bool stack()
{
    EffectEmitterDesc emitter;
    EffectModule set;
    set.operation = EffectOperation::Set;
    set.value = 2;
    EffectModule add;
    add.source = EffectSource::Parameter;
    add.operation = EffectOperation::Add;
    add.parameter = "power";
    EffectModule times;
    times.source = EffectSource::Graph;
    times.graph = {{EffectMath::Number, 0, 0, 4}, {EffectMath::Time}, {EffectMath::Multiply, 0, 1}};
    EffectModule alpha;
    alpha.source = EffectSource::Curve;
    alpha.target = EffectTarget::ParticleAlpha;
    alpha.keys = {{0, 1}, {1, 0}};
    emitter.modules = {set, add, times, alpha};
    auto restored = parse_effect_modules(serialize_effect_modules(emitter.modules));
    if (!restored.has_value() || *restored.try_value() != emitter.modules)
    {
        return false;
    }
    const std::array<std::pair<std::string, float>, 1> parameters{{{"power", 3.0f}}};
    const auto matches = [&](float a_expected)
    {
        SceneRenderSnapshot scene;
        auto remaining = k_maxViewEffectParticles;
        auto sampled = append_effect_snapshot(scene, remaining, std::span(&emitter, 1),
                                               {{}, 0.5, 123, parameters}, {});
        if (!sampled.has_value() || scene.effectEmitters.size() != 1)
        {
            return false;
        }
        const auto &out = scene.effectEmitters.front();
        return near(out.size, a_expected) && near(out.particleGradient[0][3], 1) &&
               near(out.particleGradient[1][3], 2.0f / 3.0f) && near(out.particleGradient[3][3], 0);
    };
    if (!matches(10))
    {
        return false;
    }
    std::swap(emitter.modules[1], emitter.modules[2]);
    if (!matches(7))
    {
        return false;
    }
    emitter.modules[2].isEnabled = false;
    if (!matches(4))
    {
        return false;
    }
    emitter.modules[1].graph.back().right = 2;
    return !is_valid_effect_modules(emitter.modules) &&
           !parse_effect_modules(serialize_effect_modules(emitter.modules)).has_value();
}

/// @brief 解決先が途中で失敗した場合も、呼び出し前の残量と先に描画したエフェクトを保護する
bool rollback()
{
    SceneRenderSnapshot scene;
    scene.effectEmitters.emplace_back().seed = 75;
    auto remaining = k_maxViewEffectParticles;
    std::array<EffectEmitterDesc, 3> nodes;
    nodes[1].node.kind = EffectNodeKind::SpotLight;
    nodes[2].node.kind = EffectNodeKind::Effect;
    nodes[2].node.assetId = "child";
    const auto resolve = [&](std::string_view) { return Result<std::span<const EffectEmitterDesc>>::success(nodes); };
    auto result = append_effect_snapshot(scene, remaining, nodes, {}, resolve);
    return !result.has_value() && remaining == k_maxViewEffectParticles && scene.spotLights.empty() &&
           scene.effectEmitters.size() == 1 && scene.effectEmitters.front().seed == 75;
}
} // namespace

int main(int a_argc, char **a_argv)
{
    if (a_argc != 2 || !beam(a_argv[1]))
    {
        std::cerr << "ArcBeam hierarchy, playback or save failed\n";
        return 1;
    }
    if (!timeline())
    {
        std::cerr << "Effect timeline mismatch\n";
        return 4;
    }
    if (!stack())
    {
        std::cerr << "Effect stack evaluation failed\n";
        return 2;
    }
    if (!rollback())
    {
        std::cerr << "Effect snapshot rollback failed\n";
        return 3;
    }
    return 0;
}

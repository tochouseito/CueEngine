#include <array>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include <Assets/EffectAsset.h>
#include <SceneRuntime/RenderSceneExtraction.h>

namespace
{
using namespace cue;

/// @brief 先に記述された子から後続の発生元を参照し、配列順を ID と混同していないか調べる
EffectAsset make_effect()
{
    EffectAsset asset;
    asset.assetId = "41cf614e-75ab-409d-8dd6-a81963f177dc";
    auto &nodes = asset.emitters;
    nodes.resize(2);
    nodes[1].node.id = 42;
    nodes[1].advanced.depthCollision = true;
    auto &emitter = nodes[0];
    emitter.node.id = 16;
    emitter.node.parentId = 42;
    emitter.renderMode = EffectRenderMode::Mesh;
    emitter.modelAssetId = "3a7b1972-8ed1-4239-923e-87d1d396f678";
    emitter.materialAssetId = "81f83f9f-7041-42e9-9460-3e60dc21d818";
    auto &value = emitter.advanced;
    value.worldSpace = true;
    value.columns = 8;
    value.rows = 4;
    value.fps = 23.976f;
    value.loopAtlas = false;
    value.restitution = 0.8f;
    value.eventSource = 42;
    value.trigger = EffectTrigger::Collision;
    value.childCount = 3;
    value.trailSeconds = 0.84f;
    value.segments = 9;
    value.beamNoise = 0.25f;
    value.beamFrequency = 15.0f;
    value.endWidth = 0.125f;
    value.softDistance = 0.15f;
    value.distortion = 0.7f;
    value.lighting = 0.2f;
    value.lodStart = 20;
    value.lodEnd = 90;
    value.maxDistance = 110;
    value.boundsRadius = 5;
    value.priority = 13;
    return asset;
}

/// @brief 明示的に拡張値を設定した Asset だけ形式を更新する
bool versions()
{
    auto asset = make_effect();
    const auto round_trip = [&](std::string_view a_version)
    {
        const auto text = serialize_effect_asset(asset);
        auto loaded = parse_effect_asset(text);
        return text.starts_with(a_version) && loaded.has_value() && loaded.try_value()->assetId == asset.assetId &&
               loaded.try_value()->emitters == asset.emitters;
    };
    if (!round_trip("formatVersion=7\n"))
    {
        return false;
    }
    std::swap(asset.emitters[0], asset.emitters[1]);
    if (!round_trip("formatVersion=7\n"))
    {
        return false;
    }
    asset.emitters.resize(1);
    auto &emitter = asset.emitters.front();
    emitter.advanced = {};
    if (!round_trip("formatVersion=6\n"))
    {
        return false;
    }
    emitter.node.id = 0;
    if (!round_trip("formatVersion=1\n"))
    {
        return false;
    }
    emitter.advanced.worldSpace = true;
    return round_trip("formatVersion=7\n");
}

/// @brief 外部で編集された設定の欠落・余分な列・非有限値・不正参照を読込み境界で拒否する
bool malformed()
{
    const auto original = serialize_effect_asset(make_effect());
    using replacement = std::pair<std::string_view, std::string_view>;
    constexpr std::array invalid{replacement{"formatVersion=", "6"},
                                 replacement{"emitter.0.simulation=", "2,1,0.5"},
                                 replacement{"emitter.0.simulation=", "0,1,1.1"},
                                 replacement{"emitter.0.atlas=", "0,4,24,1"},
                                 replacement{"emitter.0.atlas=", "8,4,24"},
                                 replacement{"emitter.0.atlas=", "8,4,24,1,1"},
                                 replacement{"emitter.0.atlas=", "8,4,nan,1"},
                                 replacement{"emitter.0.events=", "42,4,1"},
                                 replacement{"emitter.0.events=", "42,0,1"},
                                 replacement{"emitter.0.events=", "0,1,1"},
                                 replacement{"emitter.0.events=", "42,1,0"},
                                 replacement{"emitter.0.events=", "16,1,1"},
                                 replacement{"emitter.0.events=", "98,2,1"},
                                 replacement{"emitter.1.events=", "16,1,1"},
                                 replacement{"emitter.0.shape=", "0.1,0,0,0,1"},
                                 replacement{"emitter.0.surface=", "1,1,-0.1"},
                                 replacement{"emitter.0.budget=", "90,20,200,5,1"},
                                 replacement{"emitter.0.budget=", "20,90,200,5,256"},
                                 replacement{"emitter.0.modelAssetId=", "invalid"},
                                 replacement{"emitter.0.materialAssetId=", "invalid"}};
    for (const auto &[key, value] : invalid)
    {
        auto text = original;
        const auto field = text.find(key);
        if (field == std::string::npos)
        {
            return false;
        }
        const auto first = field + key.size();
        text.replace(first, text.find('\n', first) - first, value);
        if (parse_effect_asset(text).has_value())
        {
            std::cerr << "Accepted invalid field " << key << value << '\n';
            return false;
        }
    }
    auto text = original;
    const auto begin = text.find("emitter.0.shape=");
    text.erase(begin, text.find('\n', begin) - begin + 1);
    return !parse_effect_asset(text).has_value();
}

/// @brief 読込みを介さない編集やプレビューにも同じ制限が働くことを確かめる
bool limits()
{
    auto asset = make_effect();
    auto &nodes = asset.emitters;
    auto &settings = nodes[0].advanced;
    settings.columns = settings.rows = k_maxEffectAtlasSide;
    settings.childCount = k_maxEffectChildCount;
    settings.priority = k_maxEffectPriority;
    settings.maxDistance = k_maxEffectDistance;
    settings.segments = k_maxEffectSegments;
    if (!validate_effect_asset(asset).has_value())
    {
        return false;
    }
    nodes[1].advanced = {};
    nodes[1].node.kind = EffectNodeKind::Group;
    if (validate_effect_asset(asset).has_value())
    {
        return false;
    }
    nodes[1].node.kind = EffectNodeKind::Emitter;
    ++settings.segments;
    if (validate_effect_asset(asset).has_value())
    {
        return false;
    }
    --settings.segments;
    settings.beamNoise = std::numeric_limits<float>::infinity();
    return !validate_effect_asset(asset).has_value();
}

/// @brief 親が消えたあとに子が生まれる場合も、子の寿命まで両方の GPU 参照を保持する
bool delayed_death()
{
    auto asset = make_effect();
    auto &parent = asset.emitters[1];
    parent.lifetime = 0.25f;
    auto &child = asset.emitters[0];
    child.lifetime = 0.20f;
    child.playback.startDelay = 0.10f;
    child.advanced.trigger = EffectTrigger::Death;
    // 死亡後の残存中も親と子が同じ全体時計を使う。親の開始遅延を二重に足さない
    auto &curve = child.modules.emplace_back();
    curve.stage = EffectStage::EffectUpdate;
    curve.operation = EffectOperation::Set;
    curve.source = EffectSource::Curve;
    curve.keys = {{0, 1}, {1, 3}};
    for (const float delay : {0.0f, 0.5f})
    {
        parent.playback.startDelay = delay;
        const auto timeline = effect_timeline(asset.emitters);
        if (std::abs(timeline.end - (delay + 0.55f)) > 0.0001f || timeline.eventWindows[0] != timeline.eventWindows[1])
        {
            return false;
        }
        SceneRenderSnapshot scene;
        auto remaining = k_maxViewEffectParticles;
        EffectSampleInput input;
        input.playbackKey = 123;
        input.age = delay + 0.40;
        const auto &items = scene.effectEmitters;
        if (!append_effect_snapshot(scene, remaining, asset.emitters, input, {}).has_value() || items.size() != 2 ||
            !items[0].preserveHistory || items[1].eventSourceKey != items[0].instanceKey ||
            std::abs(items[1].size - (1.0f + 2.0f * float(input.age) / timeline.end)) > 0.0001f)
        {
            return false;
        }
        scene = {};
        remaining = k_maxViewEffectParticles;
        input.age = delay + 0.56;
        if (!append_effect_snapshot(scene, remaining, asset.emitters, input, {}).has_value() || !items.empty())
        {
            return false;
        }
    }
    return true;
}

/// @brief サンプルの保存往復、複数出力グラフの明滅、衝突元と子の対応、二周目の再現を確認する
bool spark_arc(const char *a_path)
{
    std::ifstream file(a_path, std::ios::binary);
    const std::string text(std::istreambuf_iterator<char>{file}, {});
    auto parsed = parse_effect_asset(text);
    if (!parsed.has_value())
    {
        std::cerr << parsed.try_error()->operation << '\n';
        return false;
    }
    const auto &asset = *parsed.try_value();
    const auto saved = parse_effect_asset(serialize_effect_asset(asset));
    if (!saved.has_value() || saved.try_value()->emitters != asset.emitters)
    {
        return false;
    }
    SceneRenderSnapshot scene;
    const auto sample = [&](double a_time)
    {
        scene = {};
        auto remaining = k_maxViewEffectParticles;
        EffectSampleInput input;
        input.age = a_time;
        input.playbackKey = 123;
        auto status = append_effect_snapshot(scene, remaining, saved.try_value()->emitters, input, {});
        return status.has_value() && scene.effectEmitters.size() == 9 && scene.pointLights.size() == 2;
    };
    if (!sample(0.125))
    {
        return false;
    }
    const auto &items = scene.effectEmitters;
    const auto width = items[0].size;
    const auto glow = items[0].particles.emissive;
    if (items[0].renderMode != EffectRenderMode::Beam || items[0].advanced.segments < 8 ||
        items[0].advanced.beamNoise <= 0 || items[6].renderMode != EffectRenderMode::Trail ||
        !items[6].advanced.depthCollision || items[6].advanced.lodStart <= 0 ||
        items[7].advanced.trigger != EffectTrigger::Collision || items[7].eventSourceKey != items[6].instanceKey ||
        items[7].count != items[6].count * items[7].advanced.childCount ||
        items[7].lifetimeTable.size() != k_effectLutSize)
    {
        return false;
    }
    return sample(0.375) && items[0].size < width && items[0].particles.emissive < glow && sample(2.125) &&
           items[0].size == width && items[0].particles.emissive == glow;
}
} // namespace

/// @brief 拡張設定の互換性と異常系を GPU の有無に依存せず検証する
int main(int a_argc, char **a_argv)
{
    if (!versions() || !malformed() || !limits() || !delayed_death())
    {
        std::cerr << "Effect advanced settings validation failed\n";
        return 1;
    }
    if (a_argc != 2 || !spark_arc(a_argv[1]))
    {
        std::cerr << "SparkArc sample failed\n";
        return 1;
    }
    return 0;
}

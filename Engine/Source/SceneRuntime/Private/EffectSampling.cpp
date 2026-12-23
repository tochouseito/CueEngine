#include <SceneRuntime/RenderSceneExtraction.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <new>
#include <utility>

#include <Assets/EffectAsset.h>
#include <Math/Quaternion.h>
#include <Math/Scalar.h>

namespace cue
{
namespace
{
struct LocalNode final
{
    std::array<float, 3> position;
    std::array<float, 3> rotation;
    float intensity;
    float range;
};

/// @brief 順序のあるスタックを一段ずつ適用する。値域は各パラメーターの GPU 契約と揃える
void apply_module(const EffectModule &a_module, const EffectClock &a_clock, std::size_t a_outputIndex,
                  std::uint32_t a_seed,
                  EffectParameters a_parameters, LocalNode &a_local, RenderEffectEmitter &a_emitter)
{
    using Target = EffectTarget;
    const auto assign = [&](float &a_output, float a_input, float a_min, float a_max)
    {
        switch (a_module.operation)
        {
        case EffectOperation::Add: a_output += a_input; break;
        case EffectOperation::Multiply: a_output *= a_input; break;
        default: a_output = a_input; break;
        }
        a_output = std::clamp(a_output, a_min, a_max);
    };
    const auto target = effect_output_target(a_module, a_outputIndex);
    if (target >= Target::ParticleSize && target < Target::Count)
    {
        // 寿命の正規化時刻で評価する。グラフも各出力ごとにスタック順で合成する
        auto &table = a_emitter.lifetimeTable;
        if (table.empty())
        {
            table.resize(k_effectLutSize, {1, 1, 1, 1, 1});
        }
        const auto channel = target == Target::ParticleSize ? 4u : unsigned(target) - unsigned(Target::ParticleRed);
        for (std::size_t i = 0; i < table.size(); ++i)
        {
            const float t = static_cast<float>(i) / (k_effectLutSize - 1);
            if (auto input = evaluate_effect_stage(a_module, a_clock, t, a_seed, a_parameters, a_outputIndex))
            {
                assign(table[i][channel], *input, 0, channel == 4 ? 100.0f : 1.0f);
            }
        }
        return;
    }
    const auto input = evaluate_effect_stage(a_module, a_clock, 0.0f, a_seed, a_parameters, a_outputIndex);
    if (!input)
    {
        return;
    }
    const float value = *input;
    auto &p = a_emitter.particles;
    switch (target)
    {
    case Target::Size: assign(a_emitter.size, value, 0.0001f, k_maxEffectSize); break;
    case Target::Speed: assign(a_emitter.speed, value, 0, k_maxEffectSpeed); break;
    case Target::Gravity: assign(p.gravity, value, -1000, 1000); break;
    case Target::Spread: assign(p.spread, value, 0, 10); break;
    case Target::Drag: assign(a_emitter.motion.drag, value, 0, k_maxEffectDrag); break;
    case Target::Noise: assign(a_emitter.motion.noise, value, 0, k_maxEffectNoise); break;
    case Target::Attractor: assign(a_emitter.motion.attractor, value, 0, k_maxEffectAttractor); break;
    case Target::Emissive: assign(p.emissive, value, 0, 1000); break;
    case Target::Length: assign(p.beamLength, value, 0.001f, 10000); break;
    case Target::Radius: assign(p.ringRadius, value, 0.001f, 10000); break;
    case Target::Spin: assign(p.spin, value, -1000, 1000); break;
    case Target::Red:
    case Target::Green:
    case Target::Blue:
    case Target::Alpha: assign(a_emitter.color[unsigned(target) - unsigned(Target::Red)], value, 0, 1); break;
    case Target::PositionX:
    case Target::PositionY:
    case Target::PositionZ:
        assign(a_local.position[unsigned(target) - unsigned(Target::PositionX)], value, -1.0e6f, 1.0e6f);
        break;
    case Target::RotationX:
    case Target::RotationY:
    case Target::RotationZ:
        assign(a_local.rotation[unsigned(target) - unsigned(Target::RotationX)], value, -1.0e6f, 1.0e6f);
        break;
    case Target::Intensity: assign(a_local.intensity, value, 0, 100000); break;
    case Target::Range: assign(a_local.range, value, 0.001f, 100000); break;
    default: break;
    }
}

/// @brief 親姿勢の継承は軸ごとの拡縮、回転、平行移動の順。親の負スケールで粒子幅を負にしない
[[nodiscard]] std::optional<math::floatTransform> pose_of(const math::floatTransform &a_parent,
                                                         const EffectNodeSettings &a_node, const LocalNode &a_local)
{
    const auto scale = a_node.inheritScale ? a_parent.scale : math::float3{1, 1, 1};
    const auto parentRotation = a_node.inheritRotation ? a_parent.rotation : math::floatQuaternion{};
    const auto &p = a_local.position;
    const auto &r = a_local.rotation;
    auto offset = math::rotate(parentRotation, math::float3{p[0] * scale.x, p[1] * scale.y, p[2] * scale.z});
    auto orientation = math::rotation_euler_xyz(math::float3{math::degrees_to_radians(r[0]),
        math::degrees_to_radians(r[1]), math::degrees_to_radians(r[2])});
    if (!offset.has_value() || !orientation.has_value())
    {
        return std::nullopt;
    }
    math::floatTransform result;
    result.position = offset.take_value() + (a_node.inheritPosition ? a_parent.position : math::float3{});
    result.rotation = parentRotation * orientation.take_value();
    result.scale = {a_node.scale[0] * scale.x, a_node.scale[1] * scale.y, a_node.scale[2] * scale.z};
    if (!math::is_finite(result.scale) || !math::is_finite(result.position))
    {
        return std::nullopt;
    }
    return result;
}

struct ParentPose final
{
    math::floatTransform pose;
    double time = 0;
    bool visible = true;
    bool solo = false;
};

struct Sampling final
{
    SceneRenderSnapshot &snapshot;
    std::uint32_t &remaining;
    const effectEmitterResolver &resolve;
    std::size_t instances = 0;

    /// @brief 参照先の時間は親の局所時間を使い、別 Asset の表示 ID を Preview の選択と混ぜない
    Result<void> append(std::span<const EffectEmitterDesc> a_nodes, const EffectSampleInput &a_input, std::size_t a_depth)
    {
        if (a_depth >= k_maxEffectNesting || ++instances > k_maxNestedEffectInstances ||
            a_nodes.size() > k_maxEffectEmittersPerAsset || !(a_input.age >= 0) || !std::isfinite(a_input.age))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Effect.hierarchy_limit"});
        }
        std::array<ParentPose, k_maxEffectEmittersPerAsset> poses{};
        std::array<bool, k_maxEffectEmittersPerAsset> done{};
        const bool legacy = std::ranges::all_of(a_nodes, [](const auto &a_e) { return !a_e.node.id; });
        // 子 Asset を展開しても同じ階層の発生器は共通の識別範囲に残す
        const auto scope = a_input.playbackKey ? a_input.playbackKey : instances;
        const auto eventWindows = effect_event_windows(a_nodes);
        double totalTime = 0.0;
        for (const auto &entry : a_nodes)
        {
            totalTime = (std::max)(totalTime, double(effect_playback_end(entry.playback, entry.lifetime)));
        }
        const float effectAge = totalTime > 0 ? float((std::min)(a_input.age / totalTime, 1.0)) : 0.0f;
        std::size_t processed = 0;
        while (processed < a_nodes.size())
        {
            const auto previous = processed;
            for (std::size_t index = 0; index < a_nodes.size(); ++index)
            {
                if (done[index])
                {
                    continue;
                }
                const auto &definition = a_nodes[index];
                const auto &node = definition.node;
                ParentPose parent{a_input.pose, a_input.age, true, !a_input.soloNode};
                if (node.parentId)
                {
                    const auto it = std::ranges::find(a_nodes, node.parentId, [](const auto &a_e) { return a_e.node.id; });
                    if (it == a_nodes.end() || !done[it - a_nodes.begin()])
                    {
                        continue;
                    }
                    parent = poses[it - a_nodes.begin()];
                }
                done[index] = true;
                ++processed;
                auto &current = poses[index];
                const auto id = effect_node_id(a_nodes, index);
                const auto instanceKey = effect_instance_key(scope, id);
                current.solo = parent.solo || id == a_input.soloNode;
                current.time = parent.time - definition.playback.startDelay;
                current.visible = parent.visible && node.isEnabled && parent.time >= 0 &&
                    std::ranges::find(a_input.hiddenNodes, id) == a_input.hiddenNodes.end();
                if (!current.visible)
                {
                    continue;
                }

                // 旧形式では配列の順番、新形式では永続 ID に対して乱数を安定させる
                const auto seed = a_input.seed + (node.id ? node.id - 1 : static_cast<std::uint32_t>(index)) * 0x85ebca6bu;
                auto sample = sample_effect_emitter(definition, parent.time, 0, seed);
                if (!sample && a_input.age < eventWindows[index])
                {
                    // 親の描画が終わっても、死亡位置と経過時間は子の Dispatch に必要
                    sample = sample_effect_emitter(definition, 0, 0, seed);
                    if (sample)
                    {
                        sample->ageSeconds = static_cast<float>(parent.time);
                    }
                }
                RenderEffectEmitter emitter;
                if (sample)
                {
                    emitter = std::move(*sample);
                }
                else
                {
                    emitter.color = definition.color;
                }
                LocalNode local{node.position, node.rotation, node.intensity, node.range};
                const double period = node.kind == EffectNodeKind::Emitter ?
                    effect_playback_end(definition.playback, definition.lifetime) - definition.playback.startDelay :
                    definition.lifetime;
                const double elapsed = (std::max)(current.time, 0.0);
                const double time = definition.playback.isLooping && period > 0 ? std::fmod(elapsed, period) : elapsed;
                const float age = period > 0 ? static_cast<float>((std::min)(time / period, 1.0)) : 0.0f;
                if (definition.modules.size() > k_maxEffectModules)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Effect.module_limit"});
                }
                const EffectClock clock{float(a_input.age), effectAge, float(time), age, definition.lifetime};
                const auto order = effect_module_order(definition.modules);
                for (std::size_t step = 0; step < definition.modules.size(); ++step)
                {
                    const auto slot = order[step];
                    const auto &module = definition.modules[slot];
                    if (!module.isEnabled)
                    {
                        continue;
                    }
                    const auto moduleSeed = seed + (std::uint32_t(slot) + 1u) * 0x9e3779b9u;
                    for (std::size_t output = 0; output < effect_output_count(module); ++output)
                    {
                        apply_module(module, clock, output, moduleSeed, a_input.parameters, local, emitter);
                    }
                }
                if (!emitter.lifetimeTable.empty())
                {
                    for (std::size_t i = 0; i < 4; ++i)
                    {
                        const auto &row = emitter.lifetimeTable[i * (k_effectLutSize - 1) / 3];
                        std::copy_n(row.begin(), 4, emitter.particleGradient[i].begin());
                        emitter.particleSizeCurve[i] = row[4];
                    }
                }
                auto pose = pose_of(parent.pose, node, local);
                if (!pose)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "Effect.node_transform"});
                }
                current.pose = *pose;
                if (!current.solo || node.kind == EffectNodeKind::Audio || node.kind == EffectNodeKind::Group)
                {
                    continue;
                }
                if (node.kind == EffectNodeKind::Emitter)
                {
                    if (!sample)
                    {
                        continue;
                    }
                    if (snapshot.effectEmitters.size() >= k_maxViewEffectEmitters || emitter.count > remaining)
                    {
                        ++snapshot.skippedEffectEmitters;
                        continue;
                    }
                    auto direction = math::rotate(pose->rotation, math::float3{0, 1, 0});
                    if (!direction.has_value())
                    {
                        return Result<void>::failure(*direction.try_error());
                    }
                    emitter.origin = pose->position;
                    emitter.instanceKey = instanceKey;
                    emitter.elapsedSeconds = current.time;
                    emitter.preserveHistory = a_input.playbackKey != 0;
                    if (definition.advanced.eventSource)
                    {
                        emitter.eventSourceKey = effect_instance_key(scope, definition.advanced.eventSource);
                    }
                    emitter.direction = direction.take_value();
                    if (node.id || !legacy)
                    {
                        emitter.size = std::clamp(emitter.size * std::abs(pose->scale.x), 0.0001f, k_maxEffectSize);
                        emitter.particles.beamLength =
                            std::clamp(emitter.particles.beamLength * std::abs(pose->scale.y), 0.001f, 10000.0f);
                        emitter.particles.ringRadius =
                            std::clamp(emitter.particles.ringRadius * std::abs(pose->scale.x), 0.001f, 10000.0f);
                    }
                    remaining -= emitter.count;
                    snapshot.effectEmitters.push_back(std::move(emitter));
                    continue;
                }
                if (current.time < 0 || (!definition.playback.isLooping && current.time >= definition.lifetime))
                {
                    continue;
                }
                if (node.kind == EffectNodeKind::Effect)
                {
                    if (node.assetId.empty())
                    {
                        continue;
                    }
                    if (!resolve)
                    {
                        return Result<void>::failure({ErrorCategory::InvalidState, "Effect.missing_resolver"});
                    }
                    auto nested = resolve(node.assetId);
                    if (!nested.has_value())
                    {
                        return Result<void>::failure(*nested.try_error());
                    }
                    auto result = append(*nested.try_value(), {*pose, time, seed, a_input.parameters, {}, 0, instanceKey},
                                         a_depth + 1);
                    if (!result.has_value())
                    {
                        return result;
                    }
                    continue;
                }
                if (snapshot.pointLights.size() + snapshot.spotLights.size() >= k_maxRenderPointLights)
                {
                    ++snapshot.skippedEffectEmitters;
                    continue;
                }
                const math::float3 color{emitter.color[0], emitter.color[1], emitter.color[2]};
                if (node.kind == EffectNodeKind::PointLight)
                {
                    snapshot.pointLights.push_back({pose->position, local.range, color, local.intensity,
                                                    node.castsShadow ? 1u : 0u});
                }
                else if (node.kind == EffectNodeKind::SpotLight)
                {
                    auto direction = math::rotate(pose->rotation, math::float3{0, 0, -1});
                    if (!direction.has_value())
                    {
                        return Result<void>::failure(*direction.try_error());
                    }
                    const float cone = math::degrees_to_radians(node.coneAngle);
                    snapshot.spotLights.push_back({pose->position, local.range, color, local.intensity,
                        direction.take_value(), std::cos(cone), std::cos(cone * 0.8f), node.castsShadow ? 1u : 0u});
                }
            }
            if (processed == previous)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "Effect.invalid_parent"});
            }
        }
        return Result<void>::success();
    }
};
} // namespace

Result<void> append_effect_snapshot(SceneRenderSnapshot &a_snapshot, std::uint32_t &a_remaining,
    std::span<const EffectEmitterDesc> a_nodes, const EffectSampleInput &a_input, const effectEmitterResolver &a_resolve)
{
    const auto remaining = a_remaining;
    const auto emitters = a_snapshot.effectEmitters.size();
    const auto skipped = a_snapshot.skippedEffectEmitters;
    const auto points = a_snapshot.pointLights.size();
    const auto spots = a_snapshot.spotLights.size();
    auto result = Result<void>::success();
    try
    {
        result = Sampling{a_snapshot, a_remaining, a_resolve}.append(a_nodes, a_input, 0);
    }
    catch (const std::bad_alloc &)
    {
        // 解決済みの子ノードも、失敗した部分だけが描画されないように巻き戻す
        result = Result<void>::failure({ErrorCategory::PlatformFailure, "Effect.sample_allocation"});
    }
    if (!result.has_value())
    {
        a_remaining = remaining;
        a_snapshot.skippedEffectEmitters = skipped;
        a_snapshot.effectEmitters.resize(emitters);
        a_snapshot.pointLights.resize(points);
        a_snapshot.spotLights.resize(spots);
    }
    return result;
}
} // namespace cue

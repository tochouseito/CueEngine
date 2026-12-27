#include <Assets/EffectModule.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <new>

#include <Assets/EffectAsset.h>
#include <Foundation/Utf8.h>

namespace cue
{
float effect_parent_delay(std::span<const EffectEmitterDesc> a_nodes, const EffectEmitterDesc &a_node) noexcept
{
    float delay = 0.0f;
    auto parent = a_node.node.parentId;
    for (std::size_t depth = 0; parent && depth < a_nodes.size(); ++depth)
    {
        const auto it = std::ranges::find(a_nodes, parent, [](const auto &a_item) { return a_item.node.id; });
        if (it == a_nodes.end())
        {
            break;
        }
        delay += it->playback.startDelay;
        parent = it->node.parentId;
    }
    return delay;
}

std::array<float, k_maxEffectEmittersPerAsset>
effect_event_windows(std::span<const EffectEmitterDesc> a_nodes) noexcept
{
    std::array<float, k_maxEffectEmittersPerAsset> result{};
    if (a_nodes.size() > result.size())
    {
        return result;
    }
    const auto findNode = [&](std::uint32_t a_id)
    {
        const auto it = std::ranges::find(a_nodes, a_id, [](const auto &a_node) { return a_node.node.id; });
        return static_cast<std::size_t>(it - a_nodes.begin());
    };
    for (std::size_t i = 0; i < a_nodes.size(); ++i)
    {
        if (!a_nodes[i].advanced.eventSource || !a_nodes[i].node.isEnabled)
        {
            continue;
        }
        std::array<std::size_t, k_maxEffectEmittersPerAsset> chain{};
        std::size_t length = 0;
        auto index = i;
        float end = 0;
        while (index < a_nodes.size() && length < a_nodes.size())
        {
            const auto &entry = a_nodes[index];
            if (!entry.node.isEnabled)
            {
                break;
            }
            chain[length++] = index;
            // 衝突時刻は CPU からは分からないため、寿命の末尾に衝突した場合まで残す
            end += entry.playback.startDelay + entry.lifetime;
            if (entry.advanced.eventSource)
            {
                index = findNode(entry.advanced.eventSource);
                continue;
            }
            end += entry.playback.emissionDuration;
            end += effect_parent_delay(a_nodes, entry);
            if (entry.playback.isLooping)
            {
                end = std::numeric_limits<float>::infinity();
            }
            for (auto member : std::span(chain).first(length))
            {
                result[member] = (std::max)(result[member], end);
            }
            break;
        }
    }
    return result;
}

EffectTimeline effect_timeline(std::span<const EffectEmitterDesc> a_nodes) noexcept
{
    EffectTimeline result;
    result.eventWindows = effect_event_windows(a_nodes);
    for (const auto end : result.eventWindows)
    {
        if (std::isfinite(end))
        {
            result.end = (std::max)(result.end, end);
        }
    }
    for (const auto &node : a_nodes)
    {
        if (node.node.kind != EffectNodeKind::Group)
        {
            result.end = (std::max)(result.end, effect_parent_delay(a_nodes, node) + effect_track_end(node));
            result.hasLoop |= node.playback.isLooping;
        }
    }
    if (result.end <= 0.0f)
    {
        result.end = 1.0f;
    }
    return result;
}

std::optional<double> effect_local_time(std::span<const EffectEmitterDesc> a_nodes, std::size_t a_index,
                                        double a_age) noexcept
{
    for (std::size_t depth = 0; depth < a_nodes.size() && a_index < a_nodes.size(); ++depth)
    {
        const auto &entry = a_nodes[a_index];
        a_age -= entry.playback.startDelay;
        if (!entry.node.isEnabled || !std::isfinite(a_age) || a_age < 0)
        {
            return std::nullopt;
        }
        if (!entry.node.parentId)
        {
            return a_age;
        }
        const auto parent = std::ranges::find(a_nodes, entry.node.parentId, [](const auto &a_e) { return a_e.node.id; });
        a_index = static_cast<std::size_t>(parent - a_nodes.begin());
    }
    return std::nullopt;
}

namespace
{
/// @brief Graph の未接続 Parameter や別の入力方式へ切替後に残った名前は Script へ公開しない
[[nodiscard]] bool reads_parameter(const EffectModule &a_module) noexcept
{
    if (!a_module.isEnabled || a_module.parameter.empty())
    {
        return false;
    }
    if (a_module.source != EffectSource::Graph)
    {
        return a_module.source == EffectSource::Parameter;
    }
    if (a_module.graph.empty() || !effect_graph_widths(a_module.graph))
    {
        return false;
    }
    // 各演算が参照するのは手前のノードだけなので、出力から一度逆順にたどればよい
    std::array<bool, k_maxEffectExpressions> used{};
    if (a_module.outputs.empty())
    {
        used[a_module.graph.size() - 1] = true;
    }
    for (const auto &output : a_module.outputs)
    {
        if (output.node < a_module.graph.size())
        {
            used[output.node] = true;
        }
    }
    for (auto i = a_module.graph.size(); i > 0; --i)
    {
        const auto index = i - 1;
        if (!used[index])
        {
            continue;
        }
        const auto &node = a_module.graph[index];
        if (node.op == EffectMath::Parameter)
        {
            return true;
        }
        const auto count = effect_input_count(node.op);
        if (count > 0)
        {
            used[node.left] = true;
        }
        if (count > 1)
        {
            used[node.right] = true;
        }
        if (count > 2)
        {
            used[node.third] = true;
        }
    }
    return false;
}

/// @brief シーク時に過去フレームや共有乱数の状態に依存しない
float unit_random(std::uint32_t a_seed) noexcept
{
    a_seed ^= a_seed >> 16;
    a_seed *= 0x7feb352du;
    a_seed ^= a_seed >> 15;
    a_seed *= 0x846ca68bu;
    a_seed ^= a_seed >> 16;
    return static_cast<float>(a_seed >> 8) / 16777215.0f;
}

/// @brief 式の発散をそのノードに閉じ込め、描画用の入力値へ伝播させない
float bounded(float a_value) noexcept
{
    return std::isfinite(a_value) ? std::clamp(a_value, -1.0e6f, 1.0e6f) : 0.0f;
}

/// @brief グラフは保存時点で依存順に並ぶ。後方参照を許さず一度の走査で式を評価する
float expression(const EffectExpression &a_node, float a_x, float a_y, float a_time, float a_age,
                 float a_parameter, std::uint32_t a_seed) noexcept
{
    switch (a_node.op)
    {
    case EffectMath::Number: return a_node.value;
    case EffectMath::Time: return a_time;
    case EffectMath::NormalizedAge: return a_age;
    case EffectMath::Parameter: return a_parameter;
    case EffectMath::Random: return unit_random(a_seed);
    case EffectMath::Add: return a_x + a_y;
    case EffectMath::Subtract: return a_x - a_y;
    case EffectMath::Multiply: return a_x * a_y;
    case EffectMath::Divide: return std::abs(a_y) < 1.0e-8f ? 0.0f : a_x / a_y;
    case EffectMath::Sine: return std::sin(a_x);
    case EffectMath::Cosine: return std::cos(a_x);
    case EffectMath::Abs: return std::abs(a_x);
    case EffectMath::Min: return (std::min)(a_x, a_y);
    case EffectMath::Max: return (std::max)(a_x, a_y);
    case EffectMath::Saturate: return std::clamp(a_x, 0.0f, 1.0f);
    case EffectMath::Smoothstep:
    {
        const float t = std::clamp(a_x, 0.0f, 1.0f);
        return t * t * (3 - 2 * t);
    }
    case EffectMath::Noise:
    {
        const auto base = std::floor(a_x);
        const auto key = a_seed + static_cast<std::uint32_t>(static_cast<int>(base));
        const float t = a_x - base;
        return std::lerp(unit_random(key), unit_random(key + 1), t * t * (3 - 2 * t));
    }
    default: return 0;
    }
}

/// @brief Locale に依存せず、float の往復に必要な桁を保持する
template <class T> void append(std::string &a_text, T a_value)
{
    char bytes[48];
    const auto out = std::to_chars(bytes, bytes + sizeof(bytes), a_value);
    a_text.append(bytes, out.ptr);
    a_text.push_back(',');
}

/// @brief 区切りの欠落・余分な接尾辞・桁溢れを拒否する
template <class T> bool read(std::string_view &a_text, T &a_value)
{
    const auto end = a_text.find(',');
    if (!end || end == std::string_view::npos)
    {
        return false;
    }
    const auto result = std::from_chars(a_text.data(), a_text.data() + end, a_value);
    if (result.ec != std::errc{} || result.ptr != a_text.data() + end)
    {
        return false;
    }
    a_text.remove_prefix(end + 1);
    return true;
}
} // namespace

Result<void> visit_effect_inputs(std::span<const EffectEmitterDesc> a_nodes, const effectEmitterResolver &a_resolve,
                                 const std::function<void(const EffectModule &)> &a_visit)
{
    if (!a_visit)
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "Effect.input_visitor"});
    }
    std::size_t instances = 0;
    const auto visit = [&](const auto &a_self, std::span<const EffectEmitterDesc> a_items,
                           std::size_t a_depth) -> Result<void>
    {
        if (a_depth >= k_maxEffectNesting || ++instances > k_maxNestedEffectInstances ||
            a_items.size() > k_maxEffectEmittersPerAsset)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "Effect.hierarchy_limit"});
        }
        for (std::size_t i = 0; i < a_items.size(); ++i)
        {
            // 現在の再生位置に左右されず、開始可能な階層だけを対象にする
            constexpr double k_latestStart = k_maxEffectPlaybackTime * k_maxEffectEmittersPerAsset;
            if (!effect_local_time(a_items, i, k_latestStart))
            {
                continue;
            }
            const auto &item = a_items[i];
            for (const auto &module : item.modules)
            {
                if (reads_parameter(module))
                {
                    a_visit(module);
                }
            }
            if (item.node.kind == EffectNodeKind::Effect && !item.node.assetId.empty())
            {
                if (!a_resolve)
                {
                    return Result<void>::failure({ErrorCategory::InvalidState, "Effect.missing_resolver"});
                }
                const auto child = a_resolve(item.node.assetId);
                if (!child.has_value())
                {
                    return Result<void>::failure(*child.try_error());
                }
                auto visited = a_self(a_self, *child.try_value(), a_depth + 1);
                if (!visited.has_value())
                {
                    return visited;
                }
            }
        }
        return Result<void>::success();
    };
    return visit(visit, a_nodes, 0);
}

std::array<std::size_t, k_maxEffectModules> effect_module_order(std::span<const EffectModule> a_modules) noexcept
{
    std::array<std::size_t, k_maxEffectModules> order{};
    std::array<std::size_t, static_cast<std::size_t>(EffectStage::Count)> offsets{};
    const auto count = (std::min)(order.size(), a_modules.size());
    for (const auto &module : a_modules.first(count))
    {
        auto stage = static_cast<std::size_t>(effect_stage(module));
        if (stage >= offsets.size())
        {
            return {};
        }
        ++offsets[stage];
    }
    std::size_t start = 0;
    for (auto &offset : offsets)
    {
        const auto size = offset;
        offset = start;
        start += size;
    }
    // 既存ファイルの格納順と乱数の添字を保ち、同じ段ではユーザー指定順に評価する
    for (std::size_t i = 0; i < count; ++i)
    {
        order[offsets[static_cast<std::size_t>(effect_stage(a_modules[i]))]++] = i;
    }
    return order;
}

std::optional<std::array<unsigned, k_maxEffectExpressions>> effect_graph_widths(
    std::span<const EffectExpression> a_graph) noexcept
{
    std::array<unsigned, k_maxEffectExpressions> widths{};
    if (a_graph.size() > widths.size())
    {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < a_graph.size(); ++i)
    {
        const auto &node = a_graph[i];
        const auto inputs = effect_input_count(node.op);
        if (node.op >= EffectMath::Count || (inputs > 0 && node.left >= i) || (inputs > 1 && node.right >= i) ||
            (inputs > 2 && node.third >= i))
        {
            return std::nullopt;
        }
        if (inputs == 0)
        {
            widths[i] = node.op < EffectMath::Float2 ? 1u : 2u + unsigned(node.op) - unsigned(EffectMath::Float2);
            continue;
        }
        const auto left = widths[node.left];
        if (node.op >= EffectMath::X && node.op <= EffectMath::W)
        {
            if (unsigned(node.op) - unsigned(EffectMath::X) >= left)
            {
                return std::nullopt;
            }
            widths[i] = 1;
            continue;
        }
        if (inputs == 1)
        {
            widths[i] = left;
            continue;
        }
        const auto right = widths[node.right];
        if (node.op == EffectMath::Append)
        {
            if (left + right > 4)
            {
                return std::nullopt;
            }
            widths[i] = left + right;
            continue;
        }
        if ((node.op == EffectMath::Less && (left != 1 || right != 1)) || (node.op == EffectMath::Select && left != 1))
        {
            return std::nullopt;
        }
        // 二項演算と条件分岐はスカラーだけをもう一方の幅へ拡張する
        const auto other = inputs == 3 ? widths[node.third] : left;
        if (right != other && other != 1 && right != 1)
        {
            return std::nullopt;
        }
        widths[i] = (std::max)(right, other);
    }
    return widths;
}

bool is_valid_effect_modules(std::span<const EffectModule> a_modules) noexcept
{
    if (a_modules.size() > k_maxEffectModules)
    {
        return false;
    }
    const auto valid = [](float a_value) { return a_value >= -1.0e6f && a_value <= 1.0e6f; };
    for (const auto &module : a_modules)
    {
        if (!supports_effect_stage(module.stage, module.target) || module.operation > EffectOperation::Multiply ||
            module.source > EffectSource::RandomCurves || !valid(module.value) || !valid(module.upper) ||
            module.parameter.size() > 96 || !is_valid_utf8_text(module.parameter) ||
            module.parameter.find_first_of("\r\n") != std::string::npos || module.keys.size() > k_maxEffectKeys ||
            module.graph.size() > k_maxEffectExpressions ||
            (module.source == EffectSource::Graph && module.graph.empty()) ||
            ((module.source == EffectSource::Curve || module.source == EffectSource::RandomCurves) &&
             module.keys.size() < 2))
        {
            return false;
        }
        float previous = -1;
        for (const auto &key : module.keys)
        {
            if (!(key.time > previous && key.time >= 0 && key.time <= 1 && valid(key.value) && valid(key.upper)))
            {
                return false;
            }
            previous = key.time;
        }
        const auto widths = effect_graph_widths(module.graph);
        if (!widths || (!module.outputs.empty() && module.outputs.front().target != module.target))
        {
            return false;
        }
        for (const auto &node : module.graph)
        {
            if (!valid(node.value) || !std::ranges::all_of(node.yzw, valid))
            {
                return false;
            }
        }
        std::array<bool, std::size_t(EffectTarget::Count)> written{};
        for (const auto &output : module.outputs)
        {
            if (!supports_effect_stage(effect_stage(module), output.target) || written[std::size_t(output.target)] ||
                output.node >= module.graph.size() || output.component >= (*widths)[output.node])
            {
                return false;
            }
            written[std::size_t(output.target)] = true;
        }
    }
    return true;
}

std::string serialize_effect_modules(std::span<const EffectModule> a_modules)
{
    if (a_modules.empty())
    {
        return "-";
    }
    const bool extended =
        std::ranges::any_of(a_modules,
                            [](const auto &a_module)
                            {
                                return a_module.stage != EffectStage::Auto || !a_module.outputs.empty() ||
                                       std::ranges::any_of(a_module.graph,
                                                           [](const auto &a_node)
                                                           {
                                                               return a_node.op >= EffectMath::Float2 || a_node.third ||
                                                                      a_node.yzw != std::array<float, 3>{};
                                                           });
                            });
    std::string text = extended ? "v2," : "";
    append(text, a_modules.size());
    for (const auto &module : a_modules)
    {
        if (extended)
        {
            append(text, static_cast<unsigned>(module.stage));
        }
        append(text, static_cast<unsigned>(module.target));
        append(text, static_cast<unsigned>(module.operation));
        append(text, static_cast<unsigned>(module.source));
        append(text, module.isEnabled ? 1 : 0);
        append(text, module.value);
        append(text, module.upper);
        // 名前はバイト長で区切り、カンマを含む UTF-8 もそのまま往復する
        append(text, module.parameter.size());
        text += module.parameter;
        append(text, module.keys.size());
        for (const auto &key : module.keys)
        {
            append(text, key.time);
            append(text, key.value);
            append(text, key.upper);
        }
        append(text, module.graph.size());
        for (const auto &node : module.graph)
        {
            append(text, static_cast<unsigned>(node.op));
            append(text, node.left);
            append(text, node.right);
            append(text, node.value);
            if (extended)
            {
                for (float component : node.yzw)
                {
                    append(text, component);
                }
                append(text, node.third);
            }
        }
        if (extended)
        {
            append(text, module.outputs.size());
            for (const auto &output : module.outputs)
            {
                append(text, static_cast<unsigned>(output.target));
                append(text, output.node);
                append(text, output.component);
            }
        }
    }
    return text;
}

Result<std::vector<EffectModule>> parse_effect_modules(std::string_view a_text)
{
    using ModuleResult = Result<std::vector<EffectModule>>;
    const auto invalid = [] { return ModuleResult::failure({ErrorCategory::InvalidArgument, "EffectModule.format"}); };
    try
    {
        if (a_text == "-")
        {
            return ModuleResult::success({});
        }
        const bool extended = a_text.starts_with("v2,");
        if (extended)
        {
            a_text.remove_prefix(3);
        }
        std::size_t count = 0;
        if (!read(a_text, count) || count == 0 || count > k_maxEffectModules)
        {
            return invalid();
        }
        std::vector<EffectModule> modules(count);
        for (auto &module : modules)
        {
            if (extended)
            {
                unsigned stage;
                if (!read(a_text, stage))
                {
                    return invalid();
                }
                module.stage = static_cast<EffectStage>(stage);
            }
            unsigned target, operation, source, enabled;
            std::size_t length, keys, nodes;
            if (!read(a_text, target) || !read(a_text, operation) || !read(a_text, source) || !read(a_text, enabled) ||
                enabled > 1 || !read(a_text, module.value) || !read(a_text, module.upper) || !read(a_text, length) ||
                length > 96 || length > a_text.size())
            {
                return invalid();
            }
            module.target = static_cast<EffectTarget>(target);
            module.operation = static_cast<EffectOperation>(operation);
            module.source = static_cast<EffectSource>(source);
            module.isEnabled = enabled != 0;
            module.parameter.assign(a_text.substr(0, length));
            a_text.remove_prefix(length);
            if (!read(a_text, keys) || keys > k_maxEffectKeys)
            {
                return invalid();
            }
            module.keys.resize(keys);
            for (auto &key : module.keys)
            {
                if (!read(a_text, key.time) || !read(a_text, key.value) || !read(a_text, key.upper))
                {
                    return invalid();
                }
            }
            if (!read(a_text, nodes) || nodes > k_maxEffectExpressions)
            {
                return invalid();
            }
            module.graph.resize(nodes);
            for (auto &node : module.graph)
            {
                unsigned op;
                if (!read(a_text, op) || !read(a_text, node.left) || !read(a_text, node.right) ||
                    !read(a_text, node.value))
                {
                    return invalid();
                }
                node.op = static_cast<EffectMath>(op);
                if (extended)
                {
                    if (!read(a_text, node.yzw[0]) || !read(a_text, node.yzw[1]) || !read(a_text, node.yzw[2]) ||
                        !read(a_text, node.third))
                    {
                        return invalid();
                    }
                }
                else if (node.op >= EffectMath::Float2)
                {
                    return invalid();
                }
            }
            if (extended)
            {
                std::size_t outputs;
                if (!read(a_text, outputs) || outputs > std::size_t(EffectTarget::Count))
                {
                    return invalid();
                }
                module.outputs.resize(outputs);
                for (auto &output : module.outputs)
                {
                    if (!read(a_text, target) || !read(a_text, output.node) || !read(a_text, output.component))
                    {
                        return invalid();
                    }
                    output.target = static_cast<EffectTarget>(target);
                }
            }
        }
        if (!a_text.empty() || !is_valid_effect_modules(modules))
        {
            return invalid();
        }
        return ModuleResult::success(std::move(modules));
    }
    catch (const std::bad_alloc &)
    {
        return ModuleResult::failure({ErrorCategory::PlatformFailure, "EffectModule.allocate"});
    }
}

float evaluate_effect_module(const EffectModule &a_module, float a_time, float a_age, std::uint32_t a_seed,
                             EffectParameters a_parameters, std::size_t a_output) noexcept
{
    float parameter = a_module.value;
    if (!a_module.parameter.empty())
    {
        for (const auto &[name, value] : a_parameters)
        {
            if (name == a_module.parameter)
            {
                parameter = bounded(value);
                break;
            }
        }
    }
    if (a_module.source == EffectSource::Graph)
    {
        using value = std::array<float, 4>;
        std::array<value, k_maxEffectExpressions> values{};
        const auto widths = effect_graph_widths(a_module.graph);
        if (!widths || a_module.graph.empty() || a_output >= effect_output_count(a_module))
        {
            return 0;
        }
        for (std::size_t i = 0; i < a_module.graph.size(); ++i)
        {
            const auto &node = a_module.graph[i];
            const auto inputs = effect_input_count(node.op);
            auto &result = values[i];
            if (node.op >= EffectMath::Float2 && node.op <= EffectMath::Float4)
            {
                result = {node.value, node.yzw[0], node.yzw[1], node.yzw[2]};
                continue;
            }
            if (node.op >= EffectMath::X && node.op <= EffectMath::W)
            {
                result[0] = values[node.left][unsigned(node.op) - unsigned(EffectMath::X)];
                continue;
            }
            for (unsigned c = 0; c < (*widths)[i]; ++c)
            {
                const auto component = [&](unsigned a_index)
                { return values[a_index][(*widths)[a_index] == 1 ? 0 : c]; };
                if (node.op == EffectMath::Append)
                {
                    const auto left = (*widths)[node.left];
                    result[c] = c < left ? values[node.left][c] : values[node.right][c - left];
                }
                else if (node.op == EffectMath::Select)
                {
                    result[c] = component(values[node.left][0] != 0 ? node.right : node.third);
                }
                else
                {
                    const float x = inputs > 0 ? component(node.left) : 0;
                    const float y = inputs > 1 ? component(node.right) : 0;
                    result[c] = node.op == EffectMath::Less
                                    ? float(x < y)
                                    : bounded(expression(node, x, y, a_time, a_age, parameter, a_seed + unsigned(i)));
                }
            }
        }
        if (a_module.outputs.empty())
        {
            return values[a_module.graph.size() - 1][0];
        }
        const auto &binding = a_module.outputs[a_output];
        return binding.node < a_module.graph.size() && binding.component < (*widths)[binding.node]
                   ? values[binding.node][binding.component]
                   : 0;
    }
    if (a_module.source == EffectSource::Parameter)
    {
        return parameter;
    }
    if (a_module.source == EffectSource::Random)
    {
        return std::lerp(a_module.value, a_module.upper, unit_random(a_seed));
    }
    if (a_module.source == EffectSource::Curve || a_module.source == EffectSource::RandomCurves)
    {
        const float mix = a_module.source == EffectSource::RandomCurves ? unit_random(a_seed) : 0.0f;
        const auto sample = [mix](const EffectKey &a_key) { return std::lerp(a_key.value, a_key.upper, mix); };
        for (std::size_t i = 0; i < a_module.keys.size(); ++i)
        {
            const auto &key = a_module.keys[i];
            if (a_age <= key.time)
            {
                if (i == 0)
                {
                    return sample(key);
                }
                const auto &before = a_module.keys[i - 1];
                return std::lerp(sample(before), sample(key), (a_age - before.time) / (key.time - before.time));
            }
        }
        return a_module.keys.empty() ? a_module.value : sample(a_module.keys.back());
    }
    return a_module.value;
}

std::optional<float> evaluate_effect_stage(const EffectModule &a_module, const EffectClock &a_clock,
                                           float a_particleAge, std::uint32_t a_seed, EffectParameters a_parameters,
                                           std::size_t a_output) noexcept
{
    if (!a_module.isEnabled || !supports_effect_stage(effect_stage(a_module), effect_output_target(a_module, a_output)))
    {
        return std::nullopt;
    }
    float time = 0;
    float age = 0;
    switch (effect_stage(a_module))
    {
    case EffectStage::EffectSpawn:
    case EffectStage::EmitterSpawn:
    case EffectStage::ParticleSpawn:
        // 初期化は各時計の原点で一意に決め、シークしても同じ値を復元する
        break;
    case EffectStage::EffectUpdate:
        time = a_clock.effectTime;
        age = a_clock.effectAge;
        break;
    case EffectStage::EmitterUpdate:
    case EffectStage::Renderer:
        time = a_clock.emitterTime;
        age = a_clock.emitterAge;
        break;
    case EffectStage::ParticleDeath:
        if (a_particleAge < 1)
        {
            return std::nullopt;
        }
        [[fallthrough]];
    case EffectStage::ParticleUpdate:
        age = std::clamp(a_particleAge, 0.0f, 1.0f);
        time = a_clock.particleLifetime * age;
        break;
    default:
        return std::nullopt;
    }
    return evaluate_effect_module(a_module, time, age, a_seed, a_parameters, a_output);
}
} // namespace cue

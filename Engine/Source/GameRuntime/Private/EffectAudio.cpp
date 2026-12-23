#include <GameRuntime/EffectAudio.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <span>
#include <string_view>

namespace cue
{
namespace
{
/// @brief 更新前の時刻を含めず更新後の時刻を含む。負の開始は時刻 0 の発音も対象にする
struct AudioInterval final
{
    double before = -1.0;
    double after = 0.0;
};

/// @brief 子の一周期に渡す発音範囲。境界を跨いだときの前周期末尾と新周期先頭を両方残す
struct AudioIntervals final
{
    // 初期 2 区間と、子への遷移ごとの最大 1 区間を深さ超過の判定直前まで確保する
    std::array<AudioInterval, k_maxEffectNesting + 2> regions{};
    std::size_t count = 0;

    /// @brief 長い Tick で複数周期進んだ場合も同じ効果音を一度だけ鳴らす
    void append(AudioInterval a_local, double a_duration, bool a_loop)
    {
        // 参照先の終了時刻は次の周期の先頭なので、この周期では含めない
        const double last = std::nextafter(a_duration, 0.0);
        if (!a_loop)
        {
            if (a_local.before < last)
            {
                regions[count++] = {a_local.before, (std::min)(last, a_local.after)};
            }
            return;
        }
        const auto end = std::fmod(a_local.after, a_duration);
        if (a_local.before < 0 || a_local.after - a_local.before >= a_duration)
        {
            append_prefix(a_local.after >= a_duration ? last : end);
            return;
        }
        const auto start = std::fmod(a_local.before, a_duration);
        if (end < start)
        {
            append_prefix(end);
            regions[count++] = {start, last};
        }
        else
        {
            regions[count++] = {start, end};
        }
    }

    /// @brief 開始から重なる複数の区間を一つにまとめる
    void append_prefix(double a_end)
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            if (regions[i].before < 0)
            {
                regions[i].after = (std::max)(regions[i].after, a_end);
                return;
            }
        }
        regions[count++] = {-1.0, a_end};
    }
};

/// @brief 編集中の非表示・Solo は親から継承する。子 Asset 内では別のノード ID を使う
[[nodiscard]] bool can_hear(std::span<const EffectEmitterDesc> a_nodes, std::size_t a_index,
                            const EffectAudioStep &a_step)
{
    if (a_step.hiddenNodes.empty() && !a_step.soloNode)
    {
        return true;
    }
    bool solo = !a_step.soloNode;
    for (std::size_t depth = 0; depth < a_nodes.size() && a_index < a_nodes.size(); ++depth)
    {
        const auto &node = a_nodes[a_index].node;
        const auto id = node.id ? node.id : static_cast<std::uint32_t>(a_index + 1);
        if (std::ranges::find(a_step.hiddenNodes, id) != a_step.hiddenNodes.end())
        {
            return false;
        }
        solo |= id == a_step.soloNode;
        if (!node.parentId)
        {
            return solo;
        }
        const auto parent = std::ranges::find(a_nodes, node.parentId, [](const auto &a_item) { return a_item.node.id; });
        a_index = static_cast<std::size_t>(parent - a_nodes.begin());
    }
    return false;
}
} // namespace

Result<void> emit_effect_audio(std::span<const EffectEmitterDesc> a_nodes, const EffectAudioStep &a_step,
                               const effectEmitterResolver &a_resolve, const effectSoundCallback &a_play)
{
    if (!a_play || !std::isfinite(a_step.before) || !std::isfinite(a_step.after) || a_step.after < 0.0 ||
        !std::isfinite(a_step.loopStart) || !std::isfinite(a_step.loopEnd))
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAudio.input"});
    }
    std::size_t instances = 0;
    const auto visit = [&](const auto &a_visit, std::span<const EffectEmitterDesc> a_entries,
                           std::span<const AudioInterval> a_intervals, std::size_t a_depth) -> Result<void>
    {
        if (a_depth >= k_maxEffectNesting || ++instances > k_maxNestedEffectInstances)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAudio.nesting"});
        }
        for (std::size_t i = 0; i < a_entries.size(); ++i)
        {
            const auto &entry = a_entries[i];
            const auto &node = entry.node;
            if ((node.kind != EffectNodeKind::Audio && node.kind != EffectNodeKind::Effect) ||
                node.assetId.empty() || !(entry.lifetime > 0.0f) || (!a_depth && !can_hear(a_entries, i, a_step)))
            {
                continue;
            }
            AudioIntervals child;
            for (const auto &interval : a_intervals)
            {
                const auto end = effect_local_time(a_entries, i, interval.after);
                if (!end)
                {
                    continue;
                }
                const auto start = effect_local_time(a_entries, i, interval.before).value_or(-1.0);
                if (node.kind == EffectNodeKind::Effect)
                {
                    child.append({start, *end}, entry.lifetime, entry.playback.isLooping);
                    continue;
                }
                if (start < 0 || (entry.playback.isLooping &&
                                  std::floor(start / entry.lifetime) != std::floor(*end / entry.lifetime)))
                {
                    // Mixer に無期限の Loop を残さず、Effect の周期ごとに単発 SFX を発行する
                    a_play(node.assetId, std::clamp(node.intensity, 0.0f, 1.0f));
                    break;
                }
            }
            if (child.count != 0)
            {
                if (!a_resolve)
                {
                    return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAudio.missing_resolver"});
                }
                const auto resolved = a_resolve(node.assetId);
                if (!resolved.has_value())
                {
                    return Result<void>::failure(*resolved.try_error());
                }
                auto result = a_visit(a_visit, *resolved.try_value(), std::span(child.regions).first(child.count),
                                      a_depth + 1);
                if (!result.has_value())
                {
                    return result;
                }
            }
        }
        return Result<void>::success();
    };
    AudioIntervals tick;
    // プレビューの区間再生は末尾と先頭を分け、区間外の音を再発火させない
    if (a_step.loopEnd > a_step.loopStart && a_step.loopStart >= 0.0 && a_step.after >= a_step.loopStart)
    {
        if (a_step.before < a_step.loopEnd)
        {
            tick.regions[tick.count++] = {a_step.before, std::nextafter(a_step.loopEnd, 0.0)};
        }
        const auto before = a_step.loopStart == 0.0 ? -1.0 : std::nextafter(a_step.loopStart, 0.0);
        tick.regions[tick.count++] = {before, a_step.after};
    }
    else if (a_step.after > a_step.before)
    {
        tick.regions[tick.count++] = {a_step.before, a_step.after};
    }
    return visit(visit, a_nodes, std::span(tick.regions).first(tick.count), 0);
}
} // namespace cue

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>

#include <Assets/EffectAsset.h>

namespace cue::detail
{
/// @brief 同じ定義を複数回使えるよう、現在の経路だけで循環を検出する
/// 解決した定義は全経路の検証が終わるまで Resolver の所有者が保持する
template <typename Resolver>
[[nodiscard]] Result<void> validate_effect_tree(const EffectAsset &a_root, Resolver a_resolve)
{
    std::array<std::string_view, k_maxEffectNesting> path{};
    std::size_t instances = 0;
    const auto visit = [&](const auto &a_visit, const EffectAsset &a_current, std::size_t a_depth) -> Result<void>
    {
        if (a_depth >= path.size() || ++instances > k_maxNestedEffectInstances)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "EffectAsset.nesting_limit:" + a_root.assetId});
        }
        path[a_depth] = a_current.assetId;
        for (const auto &entry : a_current.emitters)
        {
            if (entry.node.kind != EffectNodeKind::Effect)
            {
                continue;
            }
            const auto end = path.begin() + a_depth + 1;
            if (std::find(path.begin(), end, entry.node.assetId) != end)
            {
                return Result<void>::failure(
                    {ErrorCategory::InvalidArgument, "EffectAsset.circular_reference:" + entry.node.assetId});
            }
            auto nested = a_resolve(entry.node.assetId);
            if (!nested.has_value())
            {
                return Result<void>::failure(*nested.try_error());
            }
            auto valid = a_visit(a_visit, **nested.try_value(), a_depth + 1);
            if (!valid.has_value())
            {
                return valid;
            }
        }
        return Result<void>::success();
    };
    return visit(visit, a_root, 0);
}
} // namespace cue::detail

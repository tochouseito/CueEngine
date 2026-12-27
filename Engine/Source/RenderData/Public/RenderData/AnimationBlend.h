#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace cue
{
inline constexpr std::size_t k_maxAnimationBlendPoints = 32;

/// @brief Clip 番号と正規化した寄与率。0 の点は送信せず、入力が変わるまで不変の配列を共有する
struct AnimationBlendSample final
{
    std::uint16_t clip = 0;
    float weight = 0.0f;

    [[nodiscard]] bool operator==(const AnimationBlendSample &) const noexcept = default;
};

using AnimationBlendSamples = std::vector<AnimationBlendSample>;

/// @brief nullptr は単一 Clip。無効な重みや空の配列をサンプリング前に拒否する
[[nodiscard]] inline bool is_valid_animation_blend(const std::shared_ptr<const AnimationBlendSamples> &a_samples) noexcept
{
    if (!a_samples)
    {
        return true;
    }
    if (a_samples->empty() || a_samples->size() > k_maxAnimationBlendPoints)
    {
        return false;
    }
    double total = 0.0;
    for (const auto &sample : *a_samples)
    {
        if (!(sample.weight > 0.0f && sample.weight <= 1.0f))
        {
            return false;
        }
        total += sample.weight;
    }
    return std::abs(total - 1.0) <= 1.0e-5;
}
} // namespace cue

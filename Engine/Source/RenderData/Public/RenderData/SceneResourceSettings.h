#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <RenderData/EffectParticleSettings.h>

namespace cue
{
/// @brief Renderer の生成から停止まで固定する予算。転送枠の 0 は Texture 容量からの自動計算
struct SceneResourceSettings final
{
    bool enableShadowAtlas = true;
    std::uint32_t uploadMiB = 0;
    std::uint32_t reuseMiB = 16;
    std::uint32_t effectParticleBudget = k_maxViewEffectParticles;

    /// @brief 設定の保存と製品描画プレビューの差分を調べる
    bool operator==(const SceneResourceSettings &) const = default;

    /// @brief 想定外の桁数や負値が巨大な予算にならないようにする
    [[nodiscard]] bool is_valid() const noexcept
    {
        return uploadMiB <= 65536 && reuseMiB <= 65536 && effectParticleBudget >= 1 &&
               effectParticleBudget <= k_maxViewEffectParticles;
    }
};

/// @brief 粒子予算が既定なら従来の 3 項目を維持する
[[nodiscard]] inline std::string serialize_scene_resources(const SceneResourceSettings &a_value)
{
    auto text = std::string(a_value.enableShadowAtlas ? "1," : "0,") + std::to_string(a_value.uploadMiB) + "," +
                std::to_string(a_value.reuseMiB);
    if (a_value.effectParticleBudget != k_maxViewEffectParticles)
    {
        text += "," + std::to_string(a_value.effectParticleBudget);
    }
    return text;
}

/// @brief 空欄・重複・符号・余分な桁を許さず読み込む
[[nodiscard]] inline std::optional<SceneResourceSettings> parse_scene_resources(std::string_view a_text) noexcept
{
    if (!a_text.starts_with("0,") && !a_text.starts_with("1,"))
    {
        return std::nullopt;
    }
    SceneResourceSettings result;
    result.enableShadowAtlas = a_text.front() == '1';
    a_text.remove_prefix(2);
    const auto separator = a_text.find(',');
    const auto parse = [](std::string_view a_value, std::uint32_t &a_destination)
    {
        if (a_value.empty() || (a_value.size() > 1 && a_value.front() == '0'))
        {
            return false;
        }
        const auto *end = a_value.data() + a_value.size();
        const auto [ptr, error] = std::from_chars(a_value.data(), end, a_destination);
        return error == std::errc{} && ptr == end;
    };
    if (separator == std::string_view::npos || !parse(a_text.substr(0, separator), result.uploadMiB))
    {
        return std::nullopt;
    }
    a_text.remove_prefix(separator + 1);
    const auto particles = a_text.find(',');
    if (!parse(a_text.substr(0, particles), result.reuseMiB) ||
        (particles != std::string_view::npos && !parse(a_text.substr(particles + 1), result.effectParticleBudget)) ||
        !result.is_valid())
    {
        return std::nullopt;
    }
    return result;
}
} // namespace cue

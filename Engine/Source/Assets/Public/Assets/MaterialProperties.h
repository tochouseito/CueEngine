#pragma once

namespace cue
{
/// @brief 不透明 Material の金属度と知覚的粗さを 0–1 の線形値として保持する
struct MetallicRoughness final
{
    float metallic = 0.0f;
    float roughness = 1.0f;

    /// @brief 再読込みや GPU 側の値が同じ係数を保持するか比較する
    [[nodiscard]] constexpr bool operator==(const MetallicRoughness &) const noexcept = default;
};

/// @brief 描画・保存で共通に使える有限の 0–1 値かを確認する
[[nodiscard]] constexpr bool is_valid_metallic_roughness(const MetallicRoughness &a_values) noexcept
{
    return 0.0f <= a_values.metallic && a_values.metallic <= 1.0f &&
           0.0f <= a_values.roughness && a_values.roughness <= 1.0f;
}
} // namespace cue

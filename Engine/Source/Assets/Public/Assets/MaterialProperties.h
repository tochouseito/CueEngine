#pragma once

#include <limits>

namespace cue
{
/// @brief Base Color Alpha の解釈と描画順を指定する
enum class MaterialAlphaMode
{
    Opaque,
    Masked,
    Translucent,
};

/// @brief Masked では線形 Alpha が Cutoff 未満の画素を除外する
struct MaterialAlpha final
{
    MaterialAlphaMode mode = MaterialAlphaMode::Opaque;
    float cutoff = 0.5f;

    /// @brief 元 Asset と手動設定の変更を値で比較する
    [[nodiscard]] constexpr bool operator==(const MaterialAlpha &) const noexcept = default;
};

/// @brief glTF の Cutoff は 1 より大きいと全画素を除外するため、その指定も保持する
[[nodiscard]] constexpr bool is_valid_material_alpha(const MaterialAlpha &a_alpha) noexcept
{
    return (a_alpha.mode == MaterialAlphaMode::Opaque || a_alpha.mode == MaterialAlphaMode::Masked ||
            a_alpha.mode == MaterialAlphaMode::Translucent) &&
           a_alpha.cutoff >= 0.0f && a_alpha.cutoff <= (std::numeric_limits<float>::max)();
}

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

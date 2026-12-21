#pragma once

#include <limits>

#include <Math/Vector3.h>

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
/// @brief 追加の表面特性。発光は線形色で、膜と布の強度は無効を既定にする
struct SurfaceLayers final
{
    math::float3 emissive{};
    float normalScale = 1.0f;
    float occlusionStrength = 1.0f;
    float anisotropy = 0.0f;
    float clearCoat = 0.0f;
    float coatRoughness = 0.1f;
    float sheen = 0.0f;
    float anisotropyRotationDegrees = 0.0f;
    float coatNormalScale = 1.0f;
    math::float3 sheenColor{1.0f, 1.0f, 1.0f};
    float sheenRoughness = 0.5f;

    /// @brief GPU 転送世代と編集差分の比較に同じ値を使う
    [[nodiscard]] constexpr bool operator==(const SurfaceLayers &) const noexcept = default;
};

/// @brief 発光は FP16 の輝度範囲、異方性の符号は接線と従法線の切替として扱う
[[nodiscard]] constexpr bool is_valid_surface_layers(const SurfaceLayers &a_layers) noexcept
{
    const auto unit = [](float a_value) { return a_value >= 0 && a_value <= 1; };
    const auto radiance = [](float a_value) { return a_value >= 0 && a_value <= 65504; };
    return radiance(a_layers.emissive.x) && radiance(a_layers.emissive.y) && radiance(a_layers.emissive.z) &&
           a_layers.normalScale >= 0 && a_layers.normalScale <= 8 && unit(a_layers.occlusionStrength) &&
           a_layers.anisotropy >= -1 && a_layers.anisotropy <= 1 && unit(a_layers.clearCoat) &&
           unit(a_layers.coatRoughness) && unit(a_layers.sheen) &&
           a_layers.anisotropyRotationDegrees >= -360 && a_layers.anisotropyRotationDegrees <= 360 &&
           a_layers.coatNormalScale >= 0 && a_layers.coatNormalScale <= 8 && unit(a_layers.sheenColor.x) &&
           unit(a_layers.sheenColor.y) && unit(a_layers.sheenColor.z) && unit(a_layers.sheenRoughness);
}
} // namespace cue

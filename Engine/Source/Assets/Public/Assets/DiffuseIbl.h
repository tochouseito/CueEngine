#pragma once

#include <array>

#include <Foundation/Result.h>
#include <Math/Vector3.h>

namespace cue
{
struct TextureData;

/// @brief 線形 RGB の拡散照度を表す 3 Band の SH 係数。基底の正規化と Lambert の 1/π を含む
/// 順序は 1、y、z、x、xy、yz、3z²−1、xz、x²−y²。方向は回転前の Cubemap 空間
using diffuseIblCoefficients = std::array<math::float3, 9>;

/// @brief HDR Cubemap の最上位 Mip を立体角で積分し、拡散照度用の係数を生成する
/// Texture は呼出中のみ借用する。DDS の Mip を変更しない
[[nodiscard]] Result<diffuseIblCoefficients> project_diffuse_ibl(const TextureData &a_texture);
} // namespace cue

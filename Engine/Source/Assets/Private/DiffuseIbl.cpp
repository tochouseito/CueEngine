#include <Assets/DiffuseIbl.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <numbers>

#include <Assets/TextureData.h>

#include "CubemapDirection.h"

namespace cue
{
namespace
{
/// @brief RGBA16F の Little Endian 半精度成分を線形値に戻す
double decode_half(const std::byte *a_value) noexcept
{
    const auto bits = std::to_integer<unsigned>(a_value[0]) | (std::to_integer<unsigned>(a_value[1]) << 8u);
    const auto exponent = (bits >> 10u) & 31u;
    const auto mantissa = bits & 1023u;
    if (exponent == 31u)
    {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const auto value = exponent == 0u ? std::ldexp(double(mantissa), -24)
                                      : std::ldexp(double(1024u + mantissa), int(exponent) - 25);
    return (bits & 0x8000u) != 0 ? -value : value;
}

/// @brief Texel の四隅で立体角の原始関数を評価する
double solid_angle(double a_x, double a_y) noexcept
{
    return std::atan2(a_x * a_y, std::sqrt(1.0 + a_x * a_x + a_y * a_y));
}
} // namespace

Result<diffuseIblCoefficients> project_diffuse_ibl(const TextureData &a_texture)
{
    using iblResult = Result<diffuseIblCoefficients>;
    if (!a_texture.isCube || a_texture.format != TextureFormat::Rgba16Float ||
        a_texture.colorSpace != TextureColorSpace::Linear)
    {
        return iblResult::failure({ErrorCategory::InvalidArgument, "DiffuseIbl.requires_hdr_cubemap"});
    }
    const auto valid = validate_texture_data(a_texture);
    if (!valid.has_value())
    {
        return iblResult::failure(*valid.try_error());
    }

    const auto pixels = a_texture.mip_bytes();
    const auto faceStride = pixels.size() / 6;
    const auto size = a_texture.width;
    constexpr std::size_t k_texelBytes = 8;
    const double step = 2.0 / size;
    std::array<std::array<double, 3>, diffuseIblCoefficients{}.size()> integral{};
    for (std::uint32_t row = 0; row < size; ++row)
    {
        const double top = -1.0 + row * step;
        const double bottom = top + step;
        double leftEdge = solid_angle(-1.0, bottom) - solid_angle(-1.0, top);
        for (std::uint32_t column = 0; column < size; ++column)
        {
            const double left = -1.0 + column * step;
            const double right = left + step;
            const double rightEdge = solid_angle(right, bottom) - solid_angle(right, top);
            const auto weight = rightEdge - leftEdge;
            leftEdge = rightEdge;
            const auto offset = (std::size_t(row) * size + column) * k_texelBytes;
            for (std::size_t face = 0; face < 6; ++face)
            {
                const auto *texel = pixels.data() + faceStride * face + offset;
                const std::array rgb{decode_half(texel), decode_half(texel + 2), decode_half(texel + 4)};
                for (const auto value : rgb)
                {
                    if (!std::isfinite(value) || value < 0.0)
                    {
                        return iblResult::failure({ErrorCategory::InvalidArgument, "DiffuseIbl.radiance"});
                    }
                }
                const auto [x, y, z] = cubemap_direction(face, float((left + right) * 0.5),
                                                       float((top + bottom) * 0.5));
                const std::array<double, 9> basis{1.0, y, z, x, x * y, y * z, 3.0 * z * z - 1.0,
                                                  x * z, x * x - y * y};
                for (std::size_t index = 0; index < integral.size(); ++index)
                {
                    const auto weightedBasis = basis[index] * weight;
                    for (std::size_t channel = 0; channel < rgb.size(); ++channel)
                    {
                        integral[index][channel] += rgb[channel] * weightedBasis;
                    }
                }
            }
        }
    }
    // 実 SH の基底を射影と評価の両方に使う。余弦カーネルの Band 重みを 1/π で正規化する
    constexpr double pi = std::numbers::pi_v<double>;
    constexpr std::array weights{1.0 / (4.0 * pi), 1.0 / (2.0 * pi), 1.0 / (2.0 * pi), 1.0 / (2.0 * pi),
                                 15.0 / (16.0 * pi), 15.0 / (16.0 * pi), 5.0 / (64.0 * pi),
                                 15.0 / (16.0 * pi), 15.0 / (64.0 * pi)};
    diffuseIblCoefficients coefficients;
    for (std::size_t index = 0; index < coefficients.size(); ++index)
    {
        const auto &rgb = integral[index];
        coefficients[index] = {float(rgb[0] * weights[index]), float(rgb[1] * weights[index]),
                               float(rgb[2] * weights[index])};
    }
    return iblResult::success(coefficients);
}
} // namespace cue

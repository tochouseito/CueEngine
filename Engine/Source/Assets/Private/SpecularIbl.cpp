#include <Assets/SpecularIbl.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <new>
#include <numbers>
#include <span>
#include <utility>
#include <vector>

#include <Math/Vector3.h>

#include "CubemapDirection.h"

namespace cue
{
namespace
{
constexpr std::size_t k_cubeFaceCount = 6;
constexpr std::size_t k_hdrTexelBytes = 8;
constexpr float k_halfMax = 65504.0f;
constexpr auto k_maxFilterSide = 128u;
constexpr float k_pi = std::numbers::pi_v<float>;

struct CubeCoordinate final
{
    std::size_t face;
    float u;
    float v;
};

/// @brief DDS の面軸を逆変換し、単位長を仮定せずに Cube 上の座標を求める
CubeCoordinate locate_direction(const math::float3 &a_direction) noexcept
{
    const auto [x, y, z] = a_direction;
    const auto ax = std::abs(x);
    const auto ay = std::abs(y);
    const auto az = std::abs(z);
    if (ax >= ay && ax >= az)
    {
        return {x >= 0.0f ? 0u : 1u, (x >= 0.0f ? -z : z) / ax, -y / ax};
    }
    if (ay >= az)
    {
        return {y >= 0.0f ? 2u : 3u, x / ay, (y >= 0.0f ? z : -z) / ay};
    }
    return {z >= 0.0f ? 4u : 5u, (z >= 0.0f ? x : -x) / az, -y / az};
}

/// @brief Texel 中心の座標を [-1, 1] に写す。隣接面を読む時は範囲外も扱う
float texel_center(int a_texel, int a_size) noexcept
{
    return (2.0f * static_cast<float>(a_texel) + 1.0f) / static_cast<float>(a_size) - 1.0f;
}

/// @brief 既存の DDS 面配置から法線と異なる空間を作らないよう、面軸を共通化する
math::float3 cube_direction(std::size_t a_face, float a_u, float a_v) noexcept
{
    const auto [x, y, z] = cubemap_direction(a_face, a_u, a_v);
    return {x, y, z};
}

/// @brief 読み出し時だけ隣接面へ写し、面端で同じ Texel を繰り返さない
template <typename ReadPixel>
math::float3 sample_cube(CubeCoordinate a_coord, int a_size, ReadPixel a_read) noexcept
{
    const auto to_texel = [a_size](float a_coord)
    {
        return (a_coord * 0.5f + 0.5f) * static_cast<float>(a_size) - 0.5f;
    };
    const auto x = to_texel(a_coord.u);
    const auto y = to_texel(a_coord.v);
    const auto left = static_cast<int>(std::floor(x));
    const auto top = static_cast<int>(std::floor(y));
    const auto read = [&](int a_x, int a_y)
    {
        auto face = a_coord.face;
        if (a_x < 0 || a_x >= a_size || a_y < 0 || a_y >= a_size)
        {
            const auto across = locate_direction(cube_direction(face, texel_center(a_x, a_size),
                                                                 texel_center(a_y, a_size)));
            face = across.face;
            a_x = std::clamp(static_cast<int>(to_texel(across.u) + 0.5f), 0, a_size - 1);
            a_y = std::clamp(static_cast<int>(to_texel(across.v) + 0.5f), 0, a_size - 1);
        }
        return a_read(face, a_x, a_y);
    };
    const auto blend = [](const math::float3 &a_left, const math::float3 &a_right, float a_t)
    {
        return a_left * (1.0f - a_t) + a_right * a_t;
    };
    const float horizontal = x - static_cast<float>(left);
    const float vertical = y - static_cast<float>(top);
    return blend(blend(read(left, top), read(left + 1, top), horizontal),
                 blend(read(left, top + 1), read(left + 1, top + 1), horizontal), vertical);
}

/// @brief RGBA16F の Little Endian 表現を、Pointer の整列に依存せず読み出す
unsigned half_bits(const std::byte *a_pixel) noexcept
{
    return std::to_integer<unsigned>(a_pixel[0]) | (std::to_integer<unsigned>(a_pixel[1]) << 8u);
}

/// @brief 検証済みの非負有限 Radiance を float に戻す。符号付きゼロは同じ値に丸める
float decode_half(unsigned a_bits) noexcept
{
    const auto exponent = (a_bits >> 10u) & 31u;
    const auto mantissa = a_bits & 1023u;
    return exponent == 0u ? static_cast<float>(mantissa) * 0x1p-24f
                          : std::bit_cast<float>(((exponent + 112u) << 23u) | (mantissa << 13u));
}

/// @brief 加重平均の丸め誤差で HDR の最大値をわずかに超えても有限値で書き出す
std::uint16_t encode_half(float a_value) noexcept
{
    const auto value = std::clamp(a_value, 0.0f, k_halfMax);
    const auto bits = std::bit_cast<std::uint32_t>(value);
    const auto exponent = static_cast<int>((bits >> 23u) & 255u) - 127;
    if (exponent < -14)
    {
        return static_cast<std::uint16_t>(value * 0x1p24f + 0.5f);
    }
    const auto mantissa = ((bits & 0x7fffffu) + 0xfffu + ((bits >> 13u) & 1u)) >> 13u;
    return static_cast<std::uint16_t>((static_cast<std::uint32_t>(exponent + 15) << 10u) + mantissa);
}

struct CubePixels final
{
    int size;
    std::vector<math::float3> pixels;

    /// @brief 一つの解像度だけを保持する面連結列の Index を返す
    [[nodiscard]] std::size_t index(std::size_t a_face, int a_x, int a_y) const noexcept
    {
        return (a_face * static_cast<std::size_t>(size) + static_cast<std::size_t>(a_y)) *
                   static_cast<std::size_t>(size) + static_cast<std::size_t>(a_x);
    }

    /// @brief 入力・出力のいずれも同じ面順でサンプリングする
    [[nodiscard]] math::float3 sample(CubeCoordinate a_coord) const noexcept
    {
        return sample_cube(a_coord, size, [this](std::size_t a_face, int a_x, int a_y)
        {
            return pixels[index(a_face, a_x, a_y)];
        });
    }
};

struct HdrCube final
{
    std::span<const std::byte> bytes;
    std::size_t faceStride;
    int size;

    /// @brief 各面の Mip 0 だけを借用し、元の Mip 内容に依存しない
    [[nodiscard]] const std::byte *texel(std::size_t a_face, int a_x, int a_y) const noexcept
    {
        return bytes.data() + faceStride * a_face +
               (static_cast<std::size_t>(a_y) * size + static_cast<std::size_t>(a_x)) * k_hdrTexelBytes;
    }

    /// @brief GGX の積分に使う RGB 成分の全域を事前に検証する
    [[nodiscard]] bool is_valid() const noexcept
    {
        for (std::size_t face = 0; face < k_cubeFaceCount; ++face)
        {
            for (int y = 0; y < size; ++y)
            {
                for (int x = 0; x < size; ++x)
                {
                    const auto *pixel = texel(face, x, y);
                    for (std::size_t component = 0; component < 3; ++component)
                    {
                        const auto bits = half_bits(pixel + component * 2);
                        if (bits >= 0x7c00u && bits != 0x8000u)
                        {
                            return false;
                        }
                    }
                }
            }
        }
        return true;
    }

    /// @brief 検証済みの元画像から RGB の線形放射輝度を読み取る
    [[nodiscard]] math::float3 pixel(std::size_t a_face, int a_x, int a_y) const noexcept
    {
        const auto *source = texel(a_face, a_x, a_y);
        return {decode_half(half_bits(source)), decode_half(half_bits(source + 2)),
                decode_half(half_bits(source + 4))};
    }
};

/// @brief Importance Sampling の面積補正に使う独立した Mip を作る。NPOT の端の列も含める
std::vector<CubePixels> build_source_mips(const HdrCube &a_source)
{
    std::vector<CubePixels> result;
    result.reserve(std::bit_width(static_cast<unsigned>(a_source.size)) - 1u);
    for (int sourceSize = a_source.size; sourceSize > 1;)
    {
        const auto size = sourceSize / 2;
        const auto *previous = result.empty() ? nullptr : &result.back();
        CubePixels level{size, std::vector<math::float3>(k_cubeFaceCount * size * size)};
        for (std::size_t face = 0; face < k_cubeFaceCount; ++face)
        {
            for (int y = 0; y < size; ++y)
            {
                const auto top = y * sourceSize / size;
                const auto bottom = (y + 1) * sourceSize / size;
                for (int x = 0; x < size; ++x)
                {
                    const auto left = x * sourceSize / size;
                    const auto right = (x + 1) * sourceSize / size;
                    math::float3 average;
                    for (auto row = top; row < bottom; ++row)
                    {
                        for (auto column = left; column < right; ++column)
                        {
                            average += previous ? previous->pixels[previous->index(face, column, row)]
                                                : a_source.pixel(face, column, row);
                        }
                    }
                    level.pixels[level.index(face, x, y)] =
                        average * (1.0f / static_cast<float>((bottom - top) * (right - left)));
                }
            }
        }
        result.push_back(std::move(level));
        sourceSize = size;
    }
    return result;
}

struct GgxSample final
{
    math::float3 direction;
    std::size_t sourceMip;
};

/// @brief 粗さごとの GGX 半角ベクトルを半球の反射方向に変換し、全 Texel で再利用する
std::vector<GgxSample> make_samples(float a_roughness, int a_sourceSize, std::size_t a_maxMip,
                                    std::uint32_t a_count)
{
    std::vector<GgxSample> samples;
    samples.reserve(a_count);
    const auto alpha = a_roughness * a_roughness;
    const auto alphaSquared = alpha * alpha;
    const auto extent = static_cast<float>(a_sourceSize);
    const auto texelSolidAngle = (4.0f * k_pi) / (6.0f * extent * extent);
    for (std::uint32_t i = 0; i < a_count; ++i)
    {
        // Base 2 の Radical Inverse で一様系列を並べ、粗い Mip の偏りを抑える
        auto index = i;
        float radical = 0.0f;
        for (float bitWeight = 0.5f; index != 0u; bitWeight *= 0.5f, index >>= 1u)
        {
            radical += static_cast<float>(index & 1u) * bitWeight;
        }
        const auto denominator = 1.0f - radical + alphaSquared * radical;
        const auto halfCosineSquared = (1.0f - radical) / denominator;
        const auto cosine = 2.0f * halfCosineSquared - 1.0f;
        if (cosine <= 0.0f)
        {
            continue;
        }
        const auto sine = std::sqrt((1.0f + cosine) * (1.0f - cosine));
        const auto azimuth = (2.0f * k_pi) * static_cast<float>(i) / static_cast<float>(a_count);
        // N=V=R の時の PDF は D/4。サンプルの立体角で元画像の Mip を選び点光のエイリアスを抑える
        const auto d = (1.0f - halfCosineSquared) + alphaSquared * halfCosineSquared;
        const auto solidAngle = (4.0f * k_pi * d * d) / (static_cast<float>(a_count) * alphaSquared);
        const auto lod = 0.5f * std::log2(solidAngle / texelSolidAngle);
        const auto mip = static_cast<std::size_t>(std::clamp(lod + 0.5f, 0.0f, static_cast<float>(a_maxMip)));
        samples.push_back({{std::cos(azimuth) * sine, std::sin(azimuth) * sine, cosine}, mip});
    }
    return samples;
}

/// @brief 反射方向を法線とした GGX の加重和を求める。分母で正規化し一様な光量を保存する
math::float3 convolve(const math::float3 &a_normal, const HdrCube &a_source, std::span<const CubePixels> a_sourceMips,
                      std::span<const GgxSample> a_samples, float a_normalization) noexcept
{
    const auto up = std::abs(a_normal.y) < 0.99f ? math::float3{0.0f, 1.0f, 0.0f}
                                                  : math::float3{0.0f, 0.0f, 1.0f};
    const auto axis = math::cross(up, a_normal);
    const auto tangent = axis * (1.0f / std::sqrt(math::dot(axis, axis)));
    const auto bitangent = math::cross(a_normal, tangent);
    math::float3 sum;
    for (const auto &sample : a_samples)
    {
        const auto [x, y, weight] = sample.direction;
        const auto coord = locate_direction(tangent * x + bitangent * y + a_normal * weight);
        const auto color = sample.sourceMip > 0 ? a_sourceMips[sample.sourceMip - 1u].sample(coord)
            : sample_cube(coord, a_source.size, [&a_source](std::size_t a_face, int a_x, int a_y)
            {
                return a_source.pixel(a_face, a_x, a_y);
            });
        sum += color * weight;
    }
    return sum * a_normalization;
}

/// @brief 元の DDS の LOD に独立した GGX の Mip を格納する
void write_mip(TextureData &a_result, std::size_t a_faceStride, std::size_t a_mipOffset, int a_size,
               const CubePixels &a_filtered)
{
    for (std::size_t face = 0; face < k_cubeFaceCount; ++face)
    {
        auto *output = a_result.bytes.data() + a_faceStride * face + a_mipOffset;
        for (int y = 0; y < a_size; ++y)
        {
            for (int x = 0; x < a_size; ++x)
            {
                const auto color = a_size == a_filtered.size ? a_filtered.pixels[a_filtered.index(face, x, y)]
                    : a_filtered.sample({face, texel_center(x, a_size), texel_center(y, a_size)});
                const std::uint16_t pixel[]{encode_half(color.x), encode_half(color.y), encode_half(color.z), 0x3c00u};
                for (const auto component : pixel)
                {
                    *output++ = std::byte(component & 0xffu);
                    *output++ = std::byte(component >> 8u);
                }
            }
        }
    }
}
} // namespace

Result<TextureData> prefilter_specular_ibl(const TextureData &a_texture)
{
    using R = Result<TextureData>;
    if (!a_texture.isCube || a_texture.format != TextureFormat::Rgba16Float ||
        a_texture.colorSpace != TextureColorSpace::Linear || a_texture.width < 2)
    {
        return R::failure({ErrorCategory::InvalidArgument, "SpecularIbl.requires_hdr_cubemap"});
    }
    const auto valid = validate_texture_data(a_texture);
    if (!valid.has_value())
    {
        return R::failure(*valid.try_error());
    }
    const auto bytes = a_texture.mip_bytes();
    const HdrCube source{bytes, bytes.size() / k_cubeFaceCount, static_cast<int>(a_texture.width)};
    if (!source.is_valid())
    {
        return R::failure({ErrorCategory::InvalidArgument, "SpecularIbl.radiance"});
    }

    TextureData cube{a_texture.width, a_texture.height, a_texture.colorSpace, {}};
    cube.format = TextureFormat::Rgba16Float;
    cube.mipCount = std::bit_width(a_texture.width);
    cube.isCube = true;
    std::size_t faceStride = 0;
    for (auto size = cube.width; size != 0; size /= 2)
    {
        faceStride += std::size_t(size) * size * k_hdrTexelBytes;
    }
    if (faceStride > k_textureDataByteLimit / k_cubeFaceCount)
    {
        return R::failure({ErrorCategory::InvalidArgument, "SpecularIbl.texture_size"});
    }

    try
    {
        cube.bytes.resize(faceStride * k_cubeFaceCount);
        const auto baseBytes = std::size_t(cube.width) * cube.height * k_hdrTexelBytes;
        for (std::size_t face = 0; face < k_cubeFaceCount; ++face)
        {
            std::ranges::copy(bytes.subspan(source.faceStride * face, baseBytes),
                              cube.bytes.data() + faceStride * face);
        }
        const auto sourceMips = build_source_mips(source);
        auto destinationSize = source.size / 2;
        auto destinationOffset = baseBytes;
        for (std::uint32_t mip = 1; mip < cube.mipCount; ++mip)
        {
            const auto roughness = static_cast<float>(mip) / static_cast<float>(cube.mipCount - 1u);
            // 大きい Mip は粗いものより寄与範囲が狭い。全 Face の積分回数に上限を付ける
            const auto size = (std::min)(destinationSize, static_cast<int>(k_maxFilterSide));
            const auto sampleCount = size > 32 ? 64u : size > 8 ? 128u : 256u;
            const auto samples = make_samples(roughness, source.size, sourceMips.size(), sampleCount);
            float totalWeight = 0.0f;
            for (const auto &sample : samples)
            {
                totalWeight += sample.direction.z;
            }
            const auto inverseWeight = 1.0f / totalWeight;
            CubePixels filtered{size, std::vector<math::float3>(k_cubeFaceCount * size * size)};
            for (std::size_t face = 0; face < k_cubeFaceCount; ++face)
            {
                for (int y = 0; y < size; ++y)
                {
                    for (int x = 0; x < size; ++x)
                    {
                        const auto normal = cube_direction(face, texel_center(x, size), texel_center(y, size));
                        filtered.pixels[filtered.index(face, x, y)] =
                            convolve(normal, source, sourceMips, samples, inverseWeight);
                    }
                }
            }
            write_mip(cube, faceStride, destinationOffset, destinationSize, filtered);
            destinationOffset += std::size_t(destinationSize) * destinationSize * k_hdrTexelBytes;
            destinationSize /= 2;
        }
        return R::success(std::move(cube));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "SpecularIbl.allocation"});
    }
}
Result<std::shared_ptr<const TextureResource>> make_specular_ibl_preview(const TextureResource &a_source)
{
    using previewResult = Result<std::shared_ptr<const TextureResource>>;
    auto filtered = prefilter_specular_ibl(a_source.data);
    if (!filtered.has_value())
    {
        return previewResult::failure(*filtered.try_error());
    }
    try
    {
        return previewResult::success(std::make_shared<TextureResource>(TextureResource{
            filtered.take_value(), a_source.assetId}));
    }
    catch (const std::bad_alloc &)
    {
        return previewResult::failure({ErrorCategory::PlatformFailure, "SpecularIbl.preview_allocation"});
    }
}
} // namespace cue

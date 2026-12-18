#include <Assets/PanoramaCubemap.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <new>
#include <numbers>
#include <string_view>
#include <utility>
#include <vector>

#include "CubemapDirection.h"

namespace cue
{
namespace
{
using rgb = std::array<float, 3>;
using pixel = std::array<std::byte, 4>;
using textureResult = Result<TextureData>;

constexpr auto k_maxFaceSize = 512u;
constexpr auto k_maxPanoramaPixels = 16u * 1024u * 1024u;
constexpr auto k_maxHdrHeaderBytes = 16u * 1024u;
constexpr auto k_halfMax = 65504.0f;

/// @brief 2:1 の全周画像だけを通し、展開後の画素数に上限を設ける
bool is_panorama_size(std::uint32_t a_width, std::uint32_t a_height) noexcept
{
    return a_height > 0 && a_width <= k_textureDimensionLimit && std::uint64_t(a_height) * 2 == a_width &&
           std::uint64_t(a_width) * a_height <= k_maxPanoramaPixels;
}

/// @brief ヘッダー行を読み、CRLF と LF を同じ形で扱う
std::string_view take_line(std::span<const std::byte> &a_input) noexcept
{
    const auto end = std::ranges::find(a_input, std::byte{'\n'});
    const auto length = static_cast<std::size_t>(end - a_input.begin());
    if (end == a_input.end())
    {
        a_input = {};
        return {};
    }
    std::string_view line{reinterpret_cast<const char *>(a_input.data()), length};
    a_input = a_input.subspan(length + 1);
    if (line.ends_with('\r'))
    {
        line.remove_suffix(1);
    }
    return line;
}

struct Axis final
{
    char coordinate = 0;
    bool isIncreasing = false;
    std::uint32_t size = 0;
};

/// @brief 解像度行の符号・軸・画素数を取り出す
bool read_axis(std::string_view &a_line, Axis &a_axis) noexcept
{
    const auto next = [&]()
    {
        const auto start = a_line.find_first_not_of(" \t");
        if (start == std::string_view::npos)
        {
            a_line = {};
            return std::string_view{};
        }
        a_line.remove_prefix(start);
        const auto end = a_line.find_first_of(" \t");
        const auto token = a_line.substr(0, end);
        a_line.remove_prefix(token.size());
        return token;
    };
    const auto direction = next();
    const auto size = next();
    if (direction.size() != 2 || (direction[0] != '+' && direction[0] != '-') ||
        (direction[1] != 'X' && direction[1] != 'Y') || size.empty())
    {
        return false;
    }
    const auto parsed = std::from_chars(size.data(), size.data() + size.size(), a_axis.size);
    a_axis.coordinate = direction[1];
    a_axis.isIncreasing = direction[0] == '+';
    return parsed.ec == std::errc{} && parsed.ptr == size.data() + size.size();
}

/// @brief チャンネル別の Radiance RLE を、走査線の範囲内に展開する
bool decode_channel(std::span<const std::byte> &a_input, std::span<pixel> a_row, std::size_t a_channel) noexcept
{
    while (!a_row.empty())
    {
        if (a_input.empty())
        {
            return false;
        }
        const auto code = std::to_integer<unsigned>(a_input.front());
        const bool repeats = code > 128;
        const auto count = repeats ? code - 128 : code;
        const auto consumed = repeats ? 1u : count;
        a_input = a_input.subspan(1);
        if (count == 0 || count > a_row.size() || consumed > a_input.size())
        {
            return false;
        }
        for (std::size_t i = 0; i < count; ++i)
        {
            a_row[i][a_channel] = a_input[repeats ? 0 : i];
        }
        a_row = a_row.subspan(count);
        a_input = a_input.subspan(consumed);
    }
    return true;
}

/// @brief 走査線単位の RGBE を読み、旧形式の連続値も同じ画素列に展開する
bool decode_scanline(std::span<const std::byte> &a_input, std::span<pixel> a_row) noexcept
{
    const auto width = a_row.size();
    if (a_input.size() < 4)
    {
        return false;
    }
    if (width >= 8 && width < 32768 && a_input[0] == std::byte{2} && a_input[1] == std::byte{2} &&
        (std::to_integer<unsigned>(a_input[2]) & 128) == 0)
    {
        const auto encodedWidth = (std::to_integer<unsigned>(a_input[2]) << 8) | std::to_integer<unsigned>(a_input[3]);
        if (encodedWidth != width)
        {
            return false;
        }
        a_input = a_input.subspan(4);
        for (std::size_t channel = 0; channel < 4; ++channel)
        {
            if (!decode_channel(a_input, a_row, channel))
            {
                return false;
            }
        }
        return true;
    }

    std::size_t position = 0;
    unsigned shift = 0;
    while (position < width)
    {
        if (a_input.size() < 4)
        {
            return false;
        }
        const pixel value{a_input[0], a_input[1], a_input[2], a_input[3]};
        a_input = a_input.subspan(4);
        if (value[0] == std::byte{1} && value[1] == std::byte{1} && value[2] == std::byte{1})
        {
            if (position == 0 || shift > 24)
            {
                return false;
            }
            const auto count = std::uint32_t(std::to_integer<unsigned>(value[3])) << shift;
            if (count > width - position)
            {
                return false;
            }
            std::ranges::fill(a_row.subspan(position, count), a_row[position - 1]);
            position += count;
            shift += 8;
        }
        else
        {
            a_row[position++] = value;
            shift = 0;
        }
    }
    return true;
}

struct RadianceImage final
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<pixel> pixels;
};

/// @brief RGBE ヘッダーを検証し、走査線を上から下、左から右へ並べ直す
Result<RadianceImage> decode_radiance(std::span<const std::byte> a_input)
{
    using imageResult = Result<RadianceImage>;
    const auto inputSize = a_input.size();
    // Radiance の形式は情報 Header と FORMAT で判別し、別形式の共有指数を受け付けない
    if (!take_line(a_input).starts_with("#?"))
    {
        return imageResult::failure({ErrorCategory::InvalidArgument, "Cubemap.radiance_signature"});
    }
    bool hasFormat = false;
    while (inputSize - a_input.size() <= k_maxHdrHeaderBytes && !a_input.empty())
    {
        const auto line = take_line(a_input);
        if (line.empty())
        {
            break;
        }
        if (line.starts_with("FORMAT="))
        {
            if (hasFormat || line != "FORMAT=32-bit_rle_rgbe")
            {
                return imageResult::failure({ErrorCategory::InvalidArgument, "Cubemap.radiance_format"});
            }
            hasFormat = true;
        }
    }
    if (!hasFormat || a_input.empty() || inputSize - a_input.size() > k_maxHdrHeaderBytes)
    {
        return imageResult::failure({ErrorCategory::InvalidArgument, "Cubemap.radiance_header"});
    }
    auto resolution = take_line(a_input);
    Axis major, minor;
    if (!read_axis(resolution, major) || !read_axis(resolution, minor) || major.coordinate == minor.coordinate ||
        resolution.find_first_not_of(" \t") != std::string_view::npos)
    {
        return imageResult::failure({ErrorCategory::InvalidArgument, "Cubemap.radiance_resolution"});
    }
    const auto width = major.coordinate == 'X' ? major.size : minor.size;
    const auto height = major.coordinate == 'Y' ? major.size : minor.size;
    if (!is_panorama_size(width, height))
    {
        return imageResult::failure({ErrorCategory::InvalidArgument, "Cubemap.panorama_dimensions"});
    }
    RadianceImage image{width, height, std::vector<pixel>(std::size_t(width) * height)};
    std::vector<pixel> row(minor.size);
    for (std::uint32_t scan = 0; scan < major.size; ++scan)
    {
        if (!decode_scanline(a_input, row))
        {
            return imageResult::failure({ErrorCategory::InvalidArgument, "Cubemap.radiance_scanline"});
        }
        const auto coordinate = [](const Axis &a_axis, std::uint32_t a_index)
        {
            const bool isForward = a_axis.isIncreasing == (a_axis.coordinate == 'X');
            return isForward ? a_index : a_axis.size - 1 - a_index;
        };
        const auto majorIndex = coordinate(major, scan);
        for (std::uint32_t sample = 0; sample < minor.size; ++sample)
        {
            const auto minorIndex = coordinate(minor, sample);
            const auto x = major.coordinate == 'X' ? majorIndex : minorIndex;
            const auto y = major.coordinate == 'Y' ? majorIndex : minorIndex;
            image.pixels[std::size_t(y) * width + x] = row[sample];
        }
    }
    return imageResult::success(std::move(image));
}

/// @brief 経度を循環させ、極だけを端の行に固定して線形色を補間する
template <typename ReadPixel>
rgb sample_panorama(const rgb &a_direction, int a_width, int a_height, ReadPixel a_readPixel)
{
    constexpr float pi = std::numbers::pi_v<float>;
    // 水平方向の中央を Camera の基準前方 -Z に揃える
    const float u = 0.5f + std::atan2(a_direction[0], -a_direction[2]) / (2.0f * pi);
    const float v = 0.5f - std::asin(std::clamp(a_direction[1], -1.0f, 1.0f)) / pi;
    const float x = u * float(a_width) - 0.5f;
    const float y = v * float(a_height) - 0.5f;
    const auto x0 = static_cast<int>(std::floor(x));
    const auto y0 = static_cast<int>(std::floor(y));
    const auto left = (x0 + a_width) % a_width;
    const auto right = (left + 1) % a_width;
    const auto top = std::clamp(y0, 0, a_height - 1);
    const auto bottom = std::clamp(y0 + 1, 0, a_height - 1);
    const auto upperLeft = a_readPixel(std::size_t(top) * a_width + left);
    const auto upperRight = a_readPixel(std::size_t(top) * a_width + right);
    const auto lowerLeft = a_readPixel(std::size_t(bottom) * a_width + left);
    const auto lowerRight = a_readPixel(std::size_t(bottom) * a_width + right);
    rgb color{};
    for (std::size_t channel = 0; channel < color.size(); ++channel)
    {
        const float upper = std::lerp(upperLeft[channel], upperRight[channel], x - float(x0));
        const float lower = std::lerp(lowerLeft[channel], lowerRight[channel], x - float(x0));
        color[channel] = std::lerp(upper, lower, y - float(y0));
    }
    return color;
}

/// @brief 線形色を 8 Bit に量子化し、sRGB の場合は DDS の色空間へ戻す
std::byte encode_byte(float a_value, bool a_isSrgb) noexcept
{
    const auto linear = std::clamp(a_value, 0.0f, 1.0f);
    const auto value = a_isSrgb ? (linear <= 0.0031308f ? linear * 12.92f
                                                       : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f)
                               : linear;
    return std::byte(static_cast<unsigned>(std::round(value * 255.0f)));
}

/// @brief 非負の範囲内の Radiance 値を IEEE 754 Binary16 の最近値へ丸める
std::uint16_t encode_half(float a_value) noexcept
{
    const auto bits = std::bit_cast<std::uint32_t>(a_value);
    const auto exponent = int((bits >> 23) & 255u) - 127;
    if (exponent < -14)
    {
        return static_cast<std::uint16_t>(std::ldexp(a_value, 24) + 0.5f);
    }
    const auto biased = std::uint32_t(exponent + 15) << 10;
    const auto rounded = ((bits & 0x7fffffu) + 0xfffu + ((bits >> 13) & 1u)) >> 13;
    return static_cast<std::uint16_t>(biased + rounded);
}

/// @brief 1 面ずつ線形色でサンプル・縮小し、DDS Subresource の順序で格納する
template <typename ReadPixel>
textureResult generate_cubemap(std::uint32_t a_width, std::uint32_t a_height, bool a_isHdr,
                                TextureColorSpace a_colorSpace, ReadPixel a_readPixel)
{
    const auto dimension = std::min(k_maxFaceSize, std::bit_floor(std::max(1u, a_height / 2)));
    TextureData cube{dimension, dimension, a_colorSpace, {}};
    cube.format = a_isHdr ? TextureFormat::Rgba16Float : TextureFormat::Rgba8;
    cube.mipCount = static_cast<std::uint32_t>(std::bit_width(dimension));
    cube.isCube = true;
    const std::size_t pixelSize = a_isHdr ? 8 : 4;
    const auto pixelsPerFace = (std::size_t{4} * dimension * dimension - 1) / 3;
    cube.bytes.reserve(pixelsPerFace * 6 * pixelSize);
    std::vector<rgb> colors(std::size_t(dimension) * dimension);

    for (std::size_t face = 0; face < 6; ++face)
    {
        for (std::uint32_t y = 0; y < dimension; ++y)
        {
            for (std::uint32_t x = 0; x < dimension; ++x)
            {
                const auto direction = cubemap_direction(face, 2.0f * (float(x) + 0.5f) / float(dimension) - 1.0f,
                                                          2.0f * (float(y) + 0.5f) / float(dimension) - 1.0f);
                auto &color = colors[std::size_t(y) * dimension + x];
                color = sample_panorama(direction, static_cast<int>(a_width), static_cast<int>(a_height), a_readPixel);
                if (a_isHdr && std::ranges::any_of(color, [](float a_value) { return a_value > k_halfMax; }))
                {
                    return textureResult::failure({ErrorCategory::InvalidArgument, "Cubemap.radiance_half_range"});
                }
            }
        }
        for (auto size = dimension; size != 0; size /= 2)
        {
            const auto mip = std::span(colors).first(std::size_t(size) * size);
            for (const auto &color : mip)
            {
                if (a_isHdr)
                {
                    const std::array<std::uint16_t, 4> texel{
                        encode_half(color[0]), encode_half(color[1]), encode_half(color[2]), 0x3c00u};
                    const auto bytes = std::as_bytes(std::span(texel));
                    cube.bytes.insert(cube.bytes.end(), bytes.begin(), bytes.end());
                }
                else
                {
                    for (const auto channel : color)
                    {
                        cube.bytes.push_back(encode_byte(channel, a_colorSpace == TextureColorSpace::Srgb));
                    }
                    cube.bytes.push_back(std::byte{255});
                }
            }
            // 次の Mip の書き位置は、まだ参照していない親 Texel より前になる
            const auto next = size / 2;
            for (std::uint32_t y = 0; y < next; ++y)
            {
                for (std::uint32_t x = 0; x < next; ++x)
                {
                    const auto corner = std::size_t(2 * y) * size + 2 * x;
                    auto &pixel = colors[std::size_t(y) * next + x];
                    for (std::size_t channel = 0; channel < pixel.size(); ++channel)
                    {
                        pixel[channel] = 0.25f * (mip[corner][channel] + mip[corner + 1][channel] +
                                                 mip[corner + size][channel] + mip[corner + size + 1][channel]);
                    }
                }
            }
        }
    }
    return textureResult::success(std::move(cube));
}
} // namespace

Result<TextureData> make_panorama_cubemap(const TextureData &a_panorama)
{
    if (a_panorama.isCube || a_panorama.format != TextureFormat::Rgba8 ||
        !is_panorama_size(a_panorama.width, a_panorama.height))
    {
        return textureResult::failure({ErrorCategory::InvalidArgument, "Cubemap.panorama_dimensions_or_format"});
    }
    const auto valid = validate_texture_data(a_panorama);
    if (!valid.has_value())
    {
        return textureResult::failure(*valid.try_error());
    }
    try
    {
        std::array<float, 256> linear{};
        const bool isSrgb = a_panorama.colorSpace == TextureColorSpace::Srgb;
        for (std::size_t i = 0; i < linear.size(); ++i)
        {
            const float value = float(i) / 255.0f;
            linear[i] = !isSrgb ? value : value <= 0.04045f ? value / 12.92f
                                                          : std::pow((value + 0.055f) / 1.055f, 2.4f);
        }
        const auto pixels = a_panorama.mip_bytes();
        const auto readPixel = [&](std::size_t a_index) -> rgb
        {
            const auto offset = a_index * 4;
            return {linear[std::to_integer<unsigned>(pixels[offset])],
                    linear[std::to_integer<unsigned>(pixels[offset + 1])],
                    linear[std::to_integer<unsigned>(pixels[offset + 2])]};
        };
        return generate_cubemap(a_panorama.width, a_panorama.height, false, a_panorama.colorSpace, readPixel);
    }
    catch (const std::bad_alloc &)
    {
        return textureResult::failure({ErrorCategory::PlatformFailure, "Cubemap.allocation"});
    }
}

Result<TextureData> make_panorama_cubemap(std::span<const std::byte> a_radianceBytes)
{
    try
    {
        auto decoded = decode_radiance(a_radianceBytes);
        if (!decoded.has_value())
        {
            return textureResult::failure(*decoded.try_error());
        }
        const auto &image = *decoded.try_value();
        const auto readPixel = [&](std::size_t a_index) -> rgb
        {
            const auto &pixel = image.pixels[a_index];
            const auto exponent = std::to_integer<int>(pixel[3]);
            const float scale = exponent == 0 ? 0.0f : std::ldexp(1.0f, exponent - 136);
            return {std::to_integer<unsigned>(pixel[0]) * scale, std::to_integer<unsigned>(pixel[1]) * scale,
                    std::to_integer<unsigned>(pixel[2]) * scale};
        };
        return generate_cubemap(image.width, image.height, true, TextureColorSpace::Linear, readPixel);
    }
    catch (const std::bad_alloc &)
    {
        return textureResult::failure({ErrorCategory::PlatformFailure, "Cubemap.allocation"});
    }
}
} // namespace cue

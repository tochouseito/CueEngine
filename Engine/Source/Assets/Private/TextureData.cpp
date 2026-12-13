#include <Assets/TextureData.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>
#include <new>
#include <optional>
#include <string_view>
#include <utility>

#include <Memory/MemoryAllocator.h>

namespace cue
{
namespace
{
struct DdsEncoding final
{
    std::uint32_t id;
    TextureFormat format;
    TextureColorSpace colorSpace;
};

// DX10 Header の数値を CPU/GPU 共通の型に変換する。Typeless と符号付き BC は受け付けない
constexpr DdsEncoding k_encodings[] = {
    {28, TextureFormat::Rgba8, TextureColorSpace::Linear},
    {29, TextureFormat::Rgba8, TextureColorSpace::Srgb},
    {71, TextureFormat::Bc1, TextureColorSpace::Linear},
    {72, TextureFormat::Bc1, TextureColorSpace::Srgb},
    {74, TextureFormat::Bc2, TextureColorSpace::Linear},
    {75, TextureFormat::Bc2, TextureColorSpace::Srgb},
    {77, TextureFormat::Bc3, TextureColorSpace::Linear},
    {78, TextureFormat::Bc3, TextureColorSpace::Srgb},
    {80, TextureFormat::Bc4, TextureColorSpace::Linear},
    {83, TextureFormat::Bc5, TextureColorSpace::Linear},
    {98, TextureFormat::Bc7, TextureColorSpace::Linear},
    {99, TextureFormat::Bc7, TextureColorSpace::Srgb},
};

/// @brief 固定サイズの DDS Header から Little Endian 整数を読む
[[nodiscard]] std::uint32_t read_u32(std::span<const std::byte> a_bytes, std::size_t a_offset) noexcept
{
    std::uint32_t value = 0;
    for (std::uint32_t index = 0; index < 4; ++index)
        value |= std::to_integer<std::uint32_t>(a_bytes[a_offset + index]) << (index * 8);
    return value;
}

/// @brief Mip 数、GPU が許容する寸法、合計バイト数を割当て前に検証する
[[nodiscard]] std::uint64_t texture_data_size(const TextureData &a_texture) noexcept
{
    const auto width = a_texture.width;
    const auto height = a_texture.height;
    const auto format = a_texture.format;
    const auto colorSpace = a_texture.colorSpace;
    if (width == 0 || height == 0 || width > k_textureDimensionLimit || height > k_textureDimensionLimit ||
        a_texture.mipCount == 0 ||
        a_texture.mipCount > static_cast<std::uint32_t>(std::bit_width((std::max)(width, height))) ||
        (colorSpace != TextureColorSpace::Linear && colorSpace != TextureColorSpace::Srgb) ||
        ((format == TextureFormat::Bc4 || format == TextureFormat::Bc5) && colorSpace != TextureColorSpace::Linear) ||
        (format != TextureFormat::Rgba8 && (width % 4 != 0 || height % 4 != 0)))
        return 0;

    std::uint64_t bytes = 0;
    for (std::uint32_t mip = 0; mip < a_texture.mipCount; ++mip)
    {
        const auto layout = texture_mip_layout(format, width, height, mip);
        bytes += std::uint64_t{layout.rowBytes} * layout.rowCount;
    }
    return bytes <= k_textureDataByteLimit ? bytes : 0;
}
} // namespace

TextureMipLayout texture_mip_layout(TextureFormat a_format, std::uint32_t a_width, std::uint32_t a_height,
                                    std::uint32_t a_mip) noexcept
{
    if (a_width == 0 || a_height == 0 || a_width > k_textureDimensionLimit || a_height > k_textureDimensionLimit ||
        a_mip >= static_cast<std::uint32_t>(std::bit_width((std::max)(a_width, a_height))))
        return {};

    const auto width = (std::max)(1u, a_width >> a_mip);
    const auto height = (std::max)(1u, a_height >> a_mip);
    if (a_format == TextureFormat::Rgba8)
        return {width * 4, height};

    // 4x4 未満の最終 Mip も、最低一つの Block を格納する
    std::uint32_t blockBytes = 0;
    switch (a_format)
    {
    case TextureFormat::Bc1:
    case TextureFormat::Bc4:
        blockBytes = 8;
        break;
    case TextureFormat::Bc2:
    case TextureFormat::Bc3:
    case TextureFormat::Bc5:
    case TextureFormat::Bc7:
        blockBytes = 16;
        break;
    default:
        return {};
    }
    return {(width + 3) / 4 * blockBytes, (height + 3) / 4};
}

std::span<const std::byte> TextureData::mip_bytes() const noexcept
{
    if (!ddsBytes)
    {
        return std::span<const std::byte>(bytes);
    }
    const auto source = ddsBytes->bytes();
    return source.size() >= k_ddsHeaderSize ? source.subspan(k_ddsHeaderSize) : std::span<const std::byte>{};
}

Result<void> validate_texture_data(const TextureData &a_texture)
{
    const auto expected = texture_data_size(a_texture);
    if (expected == 0 || expected != a_texture.mip_bytes().size())
        return Result<void>::failure({ErrorCategory::InvalidArgument, "TextureData.layout"});
    return Result<void>::success();
}

namespace
{
constexpr std::size_t k_legacyDdsHeaderSize = 128;

struct DdsTexture final
{
    TextureData data;
    std::size_t offset;
};

/// @brief 旧 FourCC のうち同じ Block 配置で GPU へ渡せる形式を得る
std::optional<TextureFormat> legacy_dds_format(std::string_view a_fourCc) noexcept
{
    if (a_fourCc == "DXT1")
    {
        return TextureFormat::Bc1;
    }
    if (a_fourCc == "DXT3")
    {
        return TextureFormat::Bc2;
    }
    if (a_fourCc == "DXT5")
    {
        return TextureFormat::Bc3;
    }
    if (a_fourCc == "ATI1" || a_fourCc == "BC4U")
    {
        return TextureFormat::Bc4;
    }
    if (a_fourCc == "ATI2" || a_fourCc == "BC5U")
    {
        return TextureFormat::Bc5;
    }
    return std::nullopt;
}

/// @brief 所有形態に関係なく DDS Header と Mip 配置を同じ条件で検証する
/// 色空間を指定する Editor 用入力に限り、DX10 より前の FourCC 形式も認める
[[nodiscard]] Result<DdsTexture> inspect_texture_dds(std::span<const std::byte> a_bytes,
                                                    std::optional<TextureColorSpace> a_sourceColorSpace = {})
{
    using R = Result<DdsTexture>;
    if (a_bytes.size() <= k_legacyDdsHeaderSize || a_bytes.size() > k_maxDdsSize ||
        std::memcmp(a_bytes.data(), "DDS ", 4) != 0 || read_u32(a_bytes, 4) != 124 || read_u32(a_bytes, 76) != 32 ||
        (read_u32(a_bytes, 80) & 4u) == 0)
    {
        return R::failure({ErrorCategory::InvalidArgument, "TextureDds.header"});
    }
    const std::string_view fourCc(reinterpret_cast<const char *>(a_bytes.data() + 84), 4);
    const bool isDx10 = fourCc == "DX10";
    const auto offset = isDx10 ? k_ddsHeaderSize : k_legacyDdsHeaderSize;
    if (a_bytes.size() <= offset || (!isDx10 && !a_sourceColorSpace))
    {
        return R::failure({ErrorCategory::InvalidArgument, "TextureDds.header"});
    }

    // Array、Cubemap、Volume は別の Resource 契約を必要とする
    if (read_u32(a_bytes, 24) > 1 || read_u32(a_bytes, 112) != 0)
    {
        return R::failure({ErrorCategory::InvalidArgument, "TextureDds.layout"});
    }
    TextureData texture;
    if (isDx10)
    {
        const auto encoding = std::ranges::find(k_encodings, read_u32(a_bytes, 128), &DdsEncoding::id);
        if (encoding == std::end(k_encodings) || read_u32(a_bytes, 132) != 3 || read_u32(a_bytes, 136) != 0 ||
            read_u32(a_bytes, 140) != 1)
        {
            return R::failure({ErrorCategory::InvalidArgument, "TextureDds.layout"});
        }
        texture.format = encoding->format;
        texture.colorSpace = a_sourceColorSpace.value_or(encoding->colorSpace);
    }
    else
    {
        const auto format = legacy_dds_format(fourCc);
        if (!format)
        {
            return R::failure({ErrorCategory::InvalidArgument, "TextureDds.format"});
        }
        texture.format = *format;
        texture.colorSpace = *a_sourceColorSpace;
    }

    texture.width = read_u32(a_bytes, 16);
    texture.height = read_u32(a_bytes, 12);
    texture.mipCount = (std::max)(1u, read_u32(a_bytes, 28));
    const auto expected = texture_data_size(texture);
    const auto payload = a_bytes.subspan(offset);
    if (expected == 0 || expected != payload.size())
    {
        return R::failure({ErrorCategory::InvalidArgument, "TextureDds.mips"});
    }

    // DDS Header は RGBA8 では行の Pitch、BC では先頭 Mip 全体のサイズを記録する
    const auto layout = texture_mip_layout(texture.format, texture.width, texture.height, 0);
    const auto pitch = texture.format == TextureFormat::Rgba8
        ? layout.rowBytes : std::uint64_t{layout.rowBytes} * layout.rowCount;
    if (read_u32(a_bytes, 20) != pitch)
    {
        return R::failure({ErrorCategory::InvalidArgument, "TextureDds.pitch"});
    }
    return R::success({std::move(texture), offset});
}

/// @brief 所有 Buffer のない入力から形式どおりに Mip 本文だけを複写する
Result<TextureData> copy_texture_dds(std::span<const std::byte> a_bytes,
                                    std::optional<TextureColorSpace> a_sourceColorSpace = {})
{
    using R = Result<TextureData>;
    auto inspected = inspect_texture_dds(a_bytes, a_sourceColorSpace);
    if (!inspected.has_value())
    {
        return R::failure(*inspected.try_error());
    }
    try
    {
        auto parsed = inspected.take_value();
        const auto payload = a_bytes.subspan(parsed.offset);
        parsed.data.bytes.assign(payload.begin(), payload.end());
        return R::success(std::move(parsed.data));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "TextureDds.allocation"});
    }
}
} // namespace

Result<TextureData> decode_texture_dds(std::span<const std::byte> a_bytes)
{
    return copy_texture_dds(a_bytes);
}

Result<TextureData> decode_texture_dds(MemoryBuffer a_bytes)
{
    using R = Result<TextureData>;
    auto inspected = inspect_texture_dds(a_bytes.bytes());
    if (!inspected.has_value())
    {
        return R::failure(*inspected.try_error());
    }
    try
    {
        auto texture = std::move(inspected.take_value().data);
        texture.ddsBytes = std::make_shared<const MemoryBuffer>(std::move(a_bytes));
        return R::success(std::move(texture));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "TextureDds.allocation"});
    }
}

Result<TextureData> decode_source_texture_dds(std::span<const std::byte> a_bytes, TextureColorSpace a_colorSpace)
{
    return copy_texture_dds(a_bytes, a_colorSpace);
}

Result<std::vector<std::byte>> cook_source_texture_dds(std::span<const std::byte> a_bytes,
                                                       TextureColorSpace a_colorSpace)
{
    using CookResult = Result<std::vector<std::byte>>;
    const auto parsed = inspect_texture_dds(a_bytes, a_colorSpace);
    if (!parsed.has_value())
    {
        return CookResult::failure(*parsed.try_error());
    }
    const auto &texture = parsed.try_value()->data;
    const auto encoding = std::ranges::find_if(k_encodings, [&](const DdsEncoding &a_entry)
    {
        return a_entry.format == texture.format && a_entry.colorSpace == texture.colorSpace;
    });
    if (encoding == std::end(k_encodings))
    {
        return CookResult::failure({ErrorCategory::InvalidArgument, "TextureDds.format"});
    }
    try
    {
        const auto payload = a_bytes.subspan(parsed.try_value()->offset);
        std::vector<std::byte> output;
        output.reserve(k_ddsHeaderSize + payload.size());
        output.resize(k_ddsHeaderSize);
        std::ranges::copy(a_bytes.first(parsed.try_value()->offset), output.begin());
        std::memcpy(output.data() + 84, "DX10", 4);
        const auto write = [&](std::size_t a_offset, std::uint32_t a_value)
        {
            for (std::size_t index = 0; index < 4; ++index)
            {
                output[a_offset + index] = static_cast<std::byte>((a_value >> (index * 8)) & 0xffu);
            }
        };
        write(128, encoding->id);
        write(132, 3); // Texture2D
        write(140, 1); // Array Size
        output.insert(output.end(), payload.begin(), payload.end());
        return CookResult::success(std::move(output));
    }
    catch (const std::bad_alloc &)
    {
        return CookResult::failure({ErrorCategory::PlatformFailure, "TextureDds.allocation"});
    }
}
} // namespace cue

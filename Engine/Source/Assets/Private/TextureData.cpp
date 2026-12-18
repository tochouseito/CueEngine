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
    {10, TextureFormat::Rgba16Float, TextureColorSpace::Linear},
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

constexpr std::uint32_t k_cubeFaceCount = 6;
constexpr std::uint32_t k_ddsCapabilityCubeFaces = 0xfe00;
constexpr std::uint32_t k_ddsDimension2d = 3;
constexpr std::uint32_t k_ddsMiscCube = 0x4;
constexpr std::size_t k_legacyDdsHeaderSize = 128;

/// @brief 連続する Texel を読む形式と、4x4 Block の形式を切り替える
[[nodiscard]] constexpr bool is_uncompressed(TextureFormat a_format) noexcept
{
    return a_format == TextureFormat::Rgba8 || a_format == TextureFormat::Rgba16Float;
}

/// @brief 固定サイズの DDS Header から Little Endian 整数を読む
[[nodiscard]] std::uint32_t read_u32(std::span<const std::byte> a_bytes, std::size_t a_offset) noexcept
{
    std::uint32_t value = 0;
    for (std::uint32_t index = 0; index < 4; ++index)
    {
        value |= std::to_integer<std::uint32_t>(a_bytes[a_offset + index]) << (index * 8);
    }
    return value;
}

/// @brief DDS Header の固定位置へ Little Endian 整数を格納する
void write_u32(std::span<std::byte> a_bytes, std::size_t a_offset, std::uint32_t a_value) noexcept
{
    for (std::uint32_t index = 0; index < 4; ++index)
    {
        a_bytes[a_offset + index] = static_cast<std::byte>((a_value >> (index * 8)) & 0xffu);
    }
}

/// @brief 固定 Header の識別子とサイズを確認してから各フィールドを借用可能にする
[[nodiscard]] bool has_dds_header(std::span<const std::byte> a_bytes) noexcept
{
    return a_bytes.size() >= k_legacyDdsHeaderSize && std::memcmp(a_bytes.data(), "DDS ", 4) == 0 &&
           read_u32(a_bytes, 4) == 124 && read_u32(a_bytes, 76) == 32 && (read_u32(a_bytes, 80) & 4u) != 0;
}

/// @brief DDS Header に記録する先頭 Mip の Pitch または Block 面積を求める
[[nodiscard]] std::uint32_t dds_pitch(const TextureData &a_texture) noexcept
{
    const auto layout = texture_mip_layout(a_texture.format, a_texture.width, a_texture.height, 0);
    return is_uncompressed(a_texture.format) ? layout.rowBytes : layout.rowBytes * layout.rowCount;
}

/// @brief Mip 数、GPU が許容する寸法、合計バイト数を割当て前に検証する
[[nodiscard]] std::uint64_t texture_data_size(const TextureData &a_texture) noexcept
{
    const auto width = a_texture.width;
    const auto height = a_texture.height;
    const auto format = a_texture.format;
    const auto colorSpace = a_texture.colorSpace;
    if (width == 0 || height == 0 || width > k_textureDimensionLimit || height > k_textureDimensionLimit ||
        (a_texture.isCube && width != height) ||
        a_texture.mipCount == 0 ||
        a_texture.mipCount > static_cast<std::uint32_t>(std::bit_width((std::max)(width, height))) ||
        std::ranges::none_of(k_encodings, [&](const DdsEncoding &a_entry)
        {
            return a_entry.format == format && a_entry.colorSpace == colorSpace;
        }) ||
        (!is_uncompressed(format) && (width % 4 != 0 || height % 4 != 0)))
    {
        return 0;
    }

    std::uint64_t bytes = 0;
    for (std::uint32_t mip = 0; mip < a_texture.mipCount; ++mip)
    {
        const auto layout = texture_mip_layout(format, width, height, mip);
        bytes += std::uint64_t{layout.rowBytes} * layout.rowCount;
    }
    if (a_texture.isCube)
    {
        bytes *= k_cubeFaceCount;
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
    {
        return {width * 4, height};
    }
    if (a_format == TextureFormat::Rgba16Float)
    {
        return {width * 8, height};
    }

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

bool is_cubemap_dds(std::span<const std::byte> a_header) noexcept
{
    if (!has_dds_header(a_header) || read_u32(a_header, 24) > 1 || read_u32(a_header, 16) == 0 ||
        read_u32(a_header, 16) != read_u32(a_header, 12))
    {
        return false;
    }

    const auto caps2 = read_u32(a_header, 112);
    if (std::memcmp(a_header.data() + 84, "DX10", 4) != 0)
    {
        return caps2 == k_ddsCapabilityCubeFaces;
    }
    return a_header.size() >= k_ddsHeaderSize && (caps2 == 0 || caps2 == k_ddsCapabilityCubeFaces) &&
           read_u32(a_header, 132) == k_ddsDimension2d && read_u32(a_header, 136) == k_ddsMiscCube &&
           read_u32(a_header, 140) == 1;
}

namespace
{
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
    if (a_bytes.size() <= k_legacyDdsHeaderSize || a_bytes.size() > k_maxDdsSize || !has_dds_header(a_bytes))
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

    // 旧 Header で面を指定する場合は全部そろった Cubemap だけを扱う
    const auto caps2 = read_u32(a_bytes, 112);
    if (read_u32(a_bytes, 24) > 1 || (caps2 != 0 && caps2 != k_ddsCapabilityCubeFaces))
    {
        return R::failure({ErrorCategory::InvalidArgument, "TextureDds.layout"});
    }
    TextureData texture;
    if (isDx10)
    {
        const auto encoding = std::ranges::find(k_encodings, read_u32(a_bytes, 128), &DdsEncoding::id);
        const auto miscFlags = read_u32(a_bytes, 136);
        texture.isCube = miscFlags == k_ddsMiscCube;
        // DX10 の Array Size は Cubemap の個数。単一 Cube は 1 と 6 面の本文を持つ
        if (encoding == std::end(k_encodings) || read_u32(a_bytes, 132) != k_ddsDimension2d ||
            (miscFlags != 0 && !texture.isCube) || read_u32(a_bytes, 140) != 1 ||
            (caps2 != 0 && !texture.isCube))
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
        texture.isCube = caps2 == k_ddsCapabilityCubeFaces;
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

    if (read_u32(a_bytes, 20) != dds_pitch(texture))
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

/// @brief 全面の本文を保ち、共通の DX10 Header を組み立てる
/// 元の Header がある場合は Alpha Mode など既存の付加情報を維持する
Result<std::vector<std::byte>> write_texture_dds(const TextureData &a_texture, std::span<const std::byte> a_payload,
                                                std::span<const std::byte> a_sourceHeader = {})
{
    using R = Result<std::vector<std::byte>>;
    const auto encoding = std::ranges::find_if(k_encodings, [&](const DdsEncoding &a_entry)
    {
        return a_entry.format == a_texture.format && a_entry.colorSpace == a_texture.colorSpace;
    });
    if (encoding == std::end(k_encodings))
    {
        return R::failure({ErrorCategory::InvalidArgument, "TextureDds.format"});
    }
    try
    {
        std::vector<std::byte> output;
        output.reserve(k_ddsHeaderSize + a_payload.size());
        output.resize(k_ddsHeaderSize);
        if (a_sourceHeader.empty())
        {
            constexpr std::uint32_t k_textureHeaderFlags = 0x1007;
            constexpr std::uint32_t k_pitchFlag = 0x8;
            constexpr std::uint32_t k_linearSizeFlag = 0x80000;
            constexpr std::uint32_t k_mipCountFlag = 0x20000;
            constexpr std::uint32_t k_textureCapability = 0x1000;
            constexpr std::uint32_t k_complexCapability = 0x8;
            constexpr std::uint32_t k_mipCapability = 0x400000;
            const auto hasMips = a_texture.mipCount > 1;
            const auto flags = k_textureHeaderFlags |
                               (is_uncompressed(a_texture.format) ? k_pitchFlag : k_linearSizeFlag) |
                               (hasMips ? k_mipCountFlag : 0);
            const auto caps = k_textureCapability | (hasMips || a_texture.isCube ? k_complexCapability : 0) |
                              (hasMips ? k_mipCapability : 0);
            std::memcpy(output.data(), "DDS ", 4);
            write_u32(output, 4, 124);
            write_u32(output, 8, flags);
            write_u32(output, 12, a_texture.height);
            write_u32(output, 16, a_texture.width);
            write_u32(output, 20, dds_pitch(a_texture));
            write_u32(output, 28, a_texture.mipCount);
            write_u32(output, 76, 32);
            write_u32(output, 80, 4); // FourCC
            write_u32(output, 108, caps);
        }
        else
        {
            std::ranges::copy(a_sourceHeader, output.begin());
        }
        std::memcpy(output.data() + 84, "DX10", 4);
        write_u32(output, 112, a_texture.isCube ? k_ddsCapabilityCubeFaces : 0);
        write_u32(output, 128, encoding->id);
        write_u32(output, 132, k_ddsDimension2d);
        write_u32(output, 136, a_texture.isCube ? k_ddsMiscCube : 0);
        write_u32(output, 140, 1); // 単一 Texture または単一 Cubemap
        output.insert(output.end(), a_payload.begin(), a_payload.end());
        return R::success(std::move(output));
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

Result<std::vector<std::byte>> encode_texture_dds(const TextureData &a_texture)
{
    const auto valid = validate_texture_data(a_texture);
    if (!valid.has_value())
    {
        return Result<std::vector<std::byte>>::failure(*valid.try_error());
    }
    return write_texture_dds(a_texture, a_texture.mip_bytes());
}

Result<std::vector<std::byte>> cook_source_texture_dds(std::span<const std::byte> a_bytes,
                                                       TextureColorSpace a_colorSpace)
{
    const auto parsed = inspect_texture_dds(a_bytes, a_colorSpace);
    if (!parsed.has_value())
    {
        return Result<std::vector<std::byte>>::failure(*parsed.try_error());
    }
    const auto &texture = *parsed.try_value();
    return write_texture_dds(texture.data, a_bytes.subspan(texture.offset), a_bytes.first(texture.offset));
}
} // namespace cue

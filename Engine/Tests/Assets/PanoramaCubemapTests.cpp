#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <string_view>

#include <Assets/DiffuseIbl.h>
#include <Assets/PanoramaCubemap.h>
#include <Assets/SpecularIbl.h>

namespace
{
/// @brief パノラマの 3 軸を RGB で示し、6 面の中心と経度の継ぎ目を検証する
bool check_ldr()
{
    constexpr int width = 128;
    constexpr int height = width / 2;
    constexpr double pi = std::numbers::pi_v<double>;
    cue::TextureData panorama{width, height, cue::TextureColorSpace::Linear, {}};
    const auto toByte = [](double a_value)
    {
        return std::byte(static_cast<unsigned>(std::round((0.5 + 0.5 * a_value) * 255.0)));
    };
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            const auto longitude = (double(x) + 0.5) / width * 2.0 * pi - pi;
            const auto latitude = pi * (0.5 - (double(y) + 0.5) / height);
            panorama.bytes.insert(panorama.bytes.end(), {
                toByte(std::sin(longitude) * std::cos(latitude)),
                toByte(std::sin(latitude)),
                toByte(-std::cos(longitude) * std::cos(latitude)),
                std::byte{255},
            });
        }
    }
    const auto converted = cue::make_panorama_cubemap(panorama);
    if (!converted.has_value())
    {
        std::fprintf(stderr, "%s\n", converted.try_error()->operation.c_str());
        return false;
    }
    const auto &cube = *converted.try_value();
    constexpr unsigned side = height / 2;
    constexpr unsigned faceBytes = (4 * side * side - 1) / 3 * 4;
    constexpr unsigned middle = (side / 2 * side + side / 2) * 4;
    if (!cube.isCube || cube.width != side || cube.height != side || cube.mipCount != 6 ||
        cube.bytes.size() != 6 * faceBytes || !cue::validate_texture_data(cube).has_value())
    {
        return false;
    }
    for (unsigned face = 0; face < 6; ++face)
    {
        const auto channel = std::to_integer<unsigned>(cube.bytes[face * faceBytes + middle + face / 2]);
        if (face % 2 == 0 ? channel < 245 : channel > 10)
        {
            return false;
        }
    }
    // +Z はパノラマの左右の端をまたぐため、両端の異なる値が同じ割合で入る
    cue::TextureData seam{4, 2, cue::TextureColorSpace::Linear, std::vector<std::byte>(32)};
    seam.bytes[0] = std::byte{255};
    seam.bytes[16] = std::byte{255};
    seam.bytes[14] = std::byte{255};
    seam.bytes[30] = std::byte{255};
    const auto wrapped = cue::make_panorama_cubemap(seam);
    return wrapped.has_value() && wrapped.try_value()->bytes[16] == std::byte{128} &&
           wrapped.try_value()->bytes[18] == std::byte{128};
}

/// @brief ネイティブ RLE の HDR と欠損 Scanline を検証し、1 を超える光量が DDS に残ることを確認する
bool check_hdr()
{
    constexpr std::string_view header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 4 +X 8\n";
    const auto text = std::as_bytes(std::span(header));
    std::vector<std::byte> bytes{text.begin(), text.end()};
    for (int y = 0; y < 4; ++y)
    {
        bytes.insert(bytes.end(), {std::byte{2}, std::byte{2}, std::byte{0}, std::byte{8},
                                   std::byte{136}, std::byte{128}, std::byte{136}, std::byte{64},
                                   std::byte{136}, std::byte{32}, std::byte{136}, std::byte{131}});
    }
    const auto converted = cue::make_panorama_cubemap(bytes);
    if (!converted.has_value())
    {
        std::fprintf(stderr, "%s\n", converted.try_error()->operation.c_str());
        return false;
    }
    const auto &cube = *converted.try_value();
    if (!cube.isCube || cube.format != cue::TextureFormat::Rgba16Float || cube.mipCount != 2 ||
        cube.bytes.size() != 6 * 5 * 8 || cube.bytes[0] != std::byte{0} || cube.bytes[1] != std::byte{0x44} ||
        cube.bytes[2] != std::byte{0} || cube.bytes[3] != std::byte{0x40})
    {
        return false;
    }
    const auto encoded = cue::encode_texture_dds(cube);
    if (!encoded.has_value())
    {
        return false;
    }
    auto decoded = cue::decode_texture_dds(*encoded.try_value());
    bytes.pop_back();
    if (!decoded.has_value() || !decoded.try_value()->isCube || decoded.try_value()->bytes != cube.bytes ||
        cue::make_panorama_cubemap(bytes).has_value())
    {
        return false;
    }
    // 一様な HDR の Lambert 照度は元の線形値。最上位以外の Mip は射影に影響しない
    auto texture = decoded.take_value();
    texture.bytes[33] = std::byte{0x7f};
    const auto projected = cue::project_diffuse_ibl(texture);
    if (!projected.has_value())
    {
        return false;
    }
    const auto &sh = *projected.try_value();
    if (std::abs(sh[0].x - 4.0f) > 1e-5f || std::abs(sh[0].y - 2.0f) > 1e-5f ||
        std::abs(sh[0].z - 1.0f) > 1e-5f)
    {
        return false;
    }
    for (std::size_t index = 1; index < sh.size(); ++index)
    {
        if (std::abs(sh[index].x) > 1e-5f || std::abs(sh[index].y) > 1e-5f || std::abs(sh[index].z) > 1e-5f)
        {
            return false;
        }
    }
    texture.bytes[1] = std::byte{0x7c};
    return !cue::project_diffuse_ibl(texture).has_value();
}

/// @brief 鏡面用 Mip の生成で画像本体を保存し、鋭い HDR の反射が粗さで広がることを確認する
bool check_specular_ibl()
{
    constexpr std::size_t side = 8;
    constexpr std::size_t pixelBytes = 8;
    constexpr std::size_t baseBytes = side * side * pixelBytes;
    cue::TextureData source{side, side, cue::TextureColorSpace::Linear, std::vector<std::byte>(6 * baseBytes)};
    source.isCube = true;
    source.format = cue::TextureFormat::Rgba16Float;
    for (std::size_t offset = 0; offset < source.bytes.size(); offset += pixelBytes)
    {
        source.bytes[offset + 7] = std::byte{0x3c};
    }
    // +Z の中央近くに、線形輝度 2 の小さな窓を置く
    source.bytes[4 * baseBytes + (3 * side + 3) * pixelBytes + 1] = std::byte{0x40};
    const auto result = cue::prefilter_specular_ibl(source);
    if (!result.has_value() || result.try_value()->mipCount != 4)
    {
        return false;
    }
    const auto &filtered = *result.try_value();
    const auto sourceBytes = source.mip_bytes();
    const auto filteredBytes = filtered.mip_bytes();
    const auto faceBytes = filteredBytes.size() / 6;
    for (std::size_t face = 0; face < 6; ++face)
    {
        if (!std::ranges::equal(sourceBytes.subspan(face * baseBytes, baseBytes),
                                filteredBytes.subspan(face * faceBytes, baseBytes)))
        {
            return false;
        }
    }
    const auto roughest = filteredBytes.subspan(5 * faceBytes - pixelBytes, pixelBytes);
    const auto roughnessRed = std::to_integer<unsigned>(roughest[0]) | (std::to_integer<unsigned>(roughest[1]) << 8u);
    return roughnessRed > 0 && roughnessRed < 0x4000;
}
} // namespace

/// @brief LDR の向きと HDR の転送用データを実行時の DDS まで検証する
int main()
{
    if (!check_ldr())
    {
        std::fputs("LDR cubemap validation failed\n", stderr);
        return 1;
    }
    if (!check_hdr())
    {
        std::fputs("HDR cubemap validation failed\n", stderr);
        return 1;
    }
    if (!check_specular_ibl())
    {
        std::fputs("Specular IBL Cubemap validation failed\n", stderr);
        return 1;
    }
    return 0;
}

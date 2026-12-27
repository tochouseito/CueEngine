#include <WindowsHost/SceneAssets.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Assets/TextureData.h>
#include <Memory/MemoryAllocator.h>
#include <Platform/FileSystem.h>

#include "../Support/TemporaryFiles.h"

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "ProjectTextureCache test failed at %d: %s\n", __LINE__, #__VA_ARGS__);                \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

constexpr std::string_view k_textureId = "67dc366c-de02-4f19-820e-e929fba54a0f";
constexpr std::string_view k_materialId = "d35cc395-7476-480e-9f8b-914fecebf70f";
constexpr std::string_view k_otherMaterialId = "7248a69e-ced0-4d74-9195-ee0ded44ec95";

// 同じ寸法とファイルサイズで画素だけ異なる、1 × 1 RGBA8 の PNG
constexpr char k_redPng[] =
    "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52"
    "\x00\x00\x00\x01\x00\x00\x00\x01\x08\x06\x00\x00\x00\x1f\x15\xc4"
    "\x89\x00\x00\x00\x0d\x49\x44\x41\x54\x78\x9c\x63\xf8\xcf\xc0\xf0"
    "\x1f\x00\x05\x00\x01\xff\x89\x99\x3d\x1d\x00\x00\x00\x00\x49\x45"
    "\x4e\x44\xae\x42\x60\x82";
constexpr char k_greenPng[] =
    "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52"
    "\x00\x00\x00\x01\x00\x00\x00\x01\x08\x06\x00\x00\x00\x1f\x15\xc4"
    "\x89\x00\x00\x00\x0d\x49\x44\x41\x54\x78\x9c\x63\x60\xf8\xcf\xf0"
    "\x1f\x00\x04\x01\x01\xff\x71\xeb\x47\xe5\x00\x00\x00\x00\x49\x45"
    "\x4e\x44\xae\x42\x60\x82";
static_assert(sizeof(k_redPng) == sizeof(k_greenPng));

/// @brief 一時 Content 内に同じ Texture を使う Material を作成する
bool write_material(cue::IFileSystem &a_files, const cue::Path &a_path, std::string_view a_id,
                    std::string_view a_color)
{
    const auto source = "version=1\nassetId=" + std::string(a_id) + "\ntype=Material\nbaseColor=" +
                        std::string(a_color) + "\nbaseColorTexture=" + std::string(k_textureId) + '\n';
    return a_files.write_all(a_path, std::as_bytes(std::span(source))).has_value();
}

/// @brief 旧 DXT5 の全 Mip を同じ Project 内で共有し、Cook 後も圧縮 Block が変わらないことを確認する
int test_dds()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    const auto source = fixture.root.join("Albedo.DDS");
    const auto material = fixture.root.join("DdsMaterial.cuemat");
    CHECK(source.has_value() && material.has_value());

    constexpr std::size_t legacyHeaderSize = 128;
    std::vector<std::byte> bytes(legacyHeaderSize + 3 * 16);
    std::ranges::copy(std::as_bytes(std::span("DDS ", 4)), bytes.begin());
    std::ranges::copy(std::as_bytes(std::span("DXT5", 4)), bytes.begin() + 84);
    const auto write = [&](std::size_t a_offset, std::uint32_t a_value)
    {
        for (std::size_t index = 0; index < 4; ++index)
        {
            bytes[a_offset + index] = static_cast<std::byte>((a_value >> (index * 8)) & 0xffu);
        }
    };
    write(4, 124); // Header Size
    write(12, 4); // Height
    write(16, 4); // Width
    write(20, 16); // Block Bytes
    write(28, 3); // Mip Count
    write(76, 32); // Pixel Format Size
    write(80, 4); // FourCC Flag
    for (std::size_t index = legacyHeaderSize; index < bytes.size(); ++index)
    {
        bytes[index] = static_cast<std::byte>(index - legacyHeaderSize);
    }
    const auto payload = std::span(bytes).subspan(legacyHeaderSize);
    CHECK(files.write_all(*source.try_value(), bytes).has_value());
    CHECK(cue::import_texture(files, fixture.root, *source.try_value(), k_textureId).has_value());
    CHECK(write_material(files, *material.try_value(), k_materialId, "1,1,1,1"));

    std::shared_ptr<const cue::ProjectTextureCache> cache;
    const auto first = cue::load_project_assets(files, fixture.root, &cache);
    CHECK(first.has_value() && cache && first.try_value()->materials.size() == 1);
    const auto texture = first.try_value()->materials.front().texture;
    CHECK(texture && texture->data.format == cue::TextureFormat::Bc3 &&
          texture->data.colorSpace == cue::TextureColorSpace::Srgb && texture->data.mipCount == 3 &&
          std::ranges::equal(texture->data.mip_bytes(), payload));
    const auto reloaded = cue::load_project_assets(files, fixture.root, &cache);
    CHECK(reloaded.has_value() && reloaded.try_value()->materials.front().texture == texture);

    // Pack は引き続き DX10 Header を要求する。Cook 前後で圧縮 Block を変更しない
    CHECK(!cue::decode_texture_dds(bytes).has_value());
    const auto cooked = cue::cook_source_texture_dds(bytes, cue::TextureColorSpace::Srgb);
    CHECK(cooked.has_value() && cooked.try_value()->size() == cue::k_ddsHeaderSize + payload.size());
    const auto packed = cue::decode_texture_dds(*cooked.try_value());
    CHECK(packed.has_value() && packed.try_value()->format == cue::TextureFormat::Bc3 &&
          packed.try_value()->colorSpace == cue::TextureColorSpace::Srgb && packed.try_value()->mipCount == 3 &&
          std::ranges::equal(packed.try_value()->mip_bytes(), payload));
    const auto lastGood = cache;
    CHECK(files.write_all(*source.try_value(), std::span(bytes).first(bytes.size() - 1)).has_value());
    CHECK(!cue::load_project_assets(files, fixture.root, &cache).has_value() && cache == lastGood);
    return 0;
}

/// @brief 面ごとに識別できる Mip を使い、Cubemap の Header と本文を検証する
int test_cubemap_dds()
{
    const auto allocator = cue::MemoryAllocator::create();
    CHECK(allocator.has_value());
    for (const auto format : {cue::TextureFormat::Rgba8, cue::TextureFormat::Rgba16Float})
    {
        cue::TextureData texture;
        texture.width = 2;
        texture.height = 2;
        texture.colorSpace = format == cue::TextureFormat::Rgba8 ? cue::TextureColorSpace::Srgb
                                                                : cue::TextureColorSpace::Linear;
        texture.format = format;
        texture.mipCount = 2;
        texture.isCube = true;
        const std::size_t texelBytes = format == cue::TextureFormat::Rgba8 ? 4 : 8;
        for (unsigned int face = 0; face < 6; ++face)
        {
            texture.bytes.insert(texture.bytes.end(), 4 * texelBytes, static_cast<std::byte>(2 * face));
            texture.bytes.insert(texture.bytes.end(), texelBytes, static_cast<std::byte>(2 * face + 1));
        }

        const auto encoded = cue::encode_texture_dds(texture);
        CHECK(encoded.has_value() && encoded.try_value()->size() == cue::k_ddsHeaderSize + 30 * texelBytes);
        const auto &dds = *encoded.try_value();
        CHECK(cue::is_cubemap_dds(std::span(dds).first(cue::k_ddsHeaderSize)));
        CHECK(!cue::is_cubemap_dds(std::span(dds).first(cue::k_ddsHeaderSize - 1)));
        const auto decoded = cue::decode_texture_dds(dds);
        CHECK(decoded.has_value() && decoded.try_value()->isCube && decoded.try_value()->mipCount == 2 &&
              decoded.try_value()->width == 2 && decoded.try_value()->height == 2 &&
              decoded.try_value()->format == format && decoded.try_value()->colorSpace == texture.colorSpace &&
              std::ranges::equal(decoded.try_value()->mip_bytes(), texture.bytes));
        const auto cooked = cue::cook_source_texture_dds(dds, texture.colorSpace);
        CHECK(cooked.has_value() && *cooked.try_value() == dds);

        // 製品 Pack の所有 Buffer 経路でも、先頭面から最終 Mip まで同じ領域を共有する
        auto buffer = (*allocator.try_value())->allocate(dds.size());
        CHECK(buffer.has_value());
        std::ranges::copy(dds, buffer.try_value()->bytes().begin());
        const auto *original = buffer.try_value()->bytes().data() + cue::k_ddsHeaderSize;
        const auto owned = cue::decode_texture_dds(buffer.take_value());
        CHECK(owned.has_value() && owned.try_value()->isCube && owned.try_value()->ddsBytes &&
              owned.try_value()->mip_bytes().data() == original &&
              std::ranges::equal(owned.try_value()->mip_bytes(), texture.bytes));

        // 面を欠いた本文、Cube Array、旧 Header と矛盾する DX10 Header を拒否する
        auto corrupted = dds;
        corrupted.resize(corrupted.size() - 5 * texelBytes);
        CHECK(!cue::decode_texture_dds(corrupted).has_value());
        corrupted = dds;
        corrupted[140] = std::byte{2};
        CHECK(!cue::is_cubemap_dds(corrupted) && !cue::decode_texture_dds(corrupted).has_value());
        corrupted = dds;
        corrupted[136] = std::byte{0};
        CHECK(!cue::is_cubemap_dds(corrupted) && !cue::decode_texture_dds(corrupted).has_value());
        corrupted = dds;
        corrupted[113] = std::byte{0x7e};
        CHECK(!cue::is_cubemap_dds(corrupted) && !cue::decode_texture_dds(corrupted).has_value());
        texture.height = 1;
        CHECK(!cue::encode_texture_dds(texture).has_value());
    }
    return 0;
}
} // namespace

/// @brief 色編集、PNG 差替え、色空間変更、読込失敗で展開済み Texture の寿命を検証する
int main()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.files && fixture.isCreated);
    auto &files = *fixture.files;
    auto png = fixture.root.join("Texture.png");
    auto sidecar = fixture.root.join("Texture.png.cuemeta");
    auto material = fixture.root.join("Material.cuemat");
    auto otherMaterial = fixture.root.join("Other.cuemat");
    CHECK(png.has_value() && sidecar.has_value() && material.has_value() && otherMaterial.has_value());

    CHECK(files.write_all(*png.try_value(), std::as_bytes(std::span(k_redPng).first<sizeof(k_redPng) - 1>())).has_value());
    CHECK(cue::import_texture(files, fixture.root, *png.try_value(), k_textureId).has_value());
    CHECK(write_material(files, *material.try_value(), k_materialId, "1,1,1,1"));
    CHECK(write_material(files, *otherMaterial.try_value(), k_otherMaterialId, "1,1,1,1"));
    const auto catalog = cue::AssetCatalog::load(files, fixture.root);
    CHECK(catalog.has_value());
    cue::RenderObjectData object;
    object.materialId = k_materialId;
    const auto selected = cue::load_project_assets(files, *catalog.try_value(), nullptr, {},
                                                   std::span<const cue::RenderObjectData>(&object, 1));
    CHECK(selected.has_value() && selected.try_value()->materials.size() == 1 &&
          selected.try_value()->materials.front().assetId == k_materialId);
    std::shared_ptr<const cue::ProjectTextureCache> cache;
    auto first = cue::load_project_assets(files, fixture.root, &cache);
    CHECK(first.has_value() && cache && first.try_value()->materials.size() == 2);
    const auto red = first.try_value()->materials.front().texture;
    CHECK(red && red == first.try_value()->materials.back().texture && red->assetId == k_textureId);
    CHECK(red->data.colorSpace == cue::TextureColorSpace::Srgb && red->data.bytes.size() == 4 &&
          red->data.bytes[0] == std::byte{255} && red->data.bytes[1] == std::byte{0});

    constexpr std::array color{0.5f, 1.0f, 1.0f, 0.6f};
    constexpr std::optional<cue::MaterialAlpha> alpha{cue::MaterialAlpha{cue::MaterialAlphaMode::Masked, 0.75f}};
    // Editor のプレビューは対象だけを書き換える。閉じると未保存の色と透過設定を残さない
    auto original = catalog.try_value()->material(k_materialId);
    CHECK(original.has_value());
    auto preview = **original.try_value();
    preview.baseColor = color;
    preview.alphaOverride = alpha;
    const auto temporary = cue::load_project_assets(files, *catalog.try_value(), &cache, {}, std::nullopt, {}, {}, &preview);
    CHECK(temporary.has_value() && temporary.try_value()->materials.size() == 2);
    for (const auto &entry : temporary.try_value()->materials)
    {
        const bool active = entry.assetId == k_materialId;
        CHECK(entry.texture == red && (entry.baseColor == color) == active && (entry.alpha == *alpha) == active);
    }
    const auto restored = cue::load_project_assets(files, fixture.root, &cache);
    CHECK(restored.has_value() && restored.try_value()->materials.size() == 2);
    for (const auto &entry : restored.try_value()->materials)
    {
        CHECK(entry.texture == red && entry.baseColor != color && entry.alpha != *alpha);
    }
    CHECK(cue::set_material_properties(files, fixture.root, *material.try_value(), color, std::nullopt, std::nullopt,
                                       &alpha).has_value());
    auto recolored = cue::load_project_assets(files, fixture.root, &cache);
    CHECK(recolored.has_value() && recolored.try_value()->materials.size() == 2);
    const auto &materials = recolored.try_value()->materials;
    const auto edited = std::ranges::find(materials, k_materialId, &cue::SceneMaterialDesc::assetId);
    CHECK(edited != materials.end() && edited->baseColor == color && edited->alpha == *alpha);
    CHECK(materials.front().texture == red && materials.back().texture == red);

    CHECK(files.write_all(*png.try_value(), std::as_bytes(std::span(k_greenPng).first<sizeof(k_greenPng) - 1>())).has_value());
    auto replaced = cue::load_project_assets(files, fixture.root, &cache);
    CHECK(replaced.has_value() && replaced.try_value()->materials.size() == 2);
    const auto green = replaced.try_value()->materials.front().texture;
    CHECK(green && green != red && green->assetId == k_textureId);
    CHECK(green->data.bytes.size() == 4 && green->data.bytes[0] == std::byte{0} && green->data.bytes[1] == std::byte{255});

    const auto linearMeta = "version=1\nassetId=" + std::string(k_textureId) + "\ntype=Texture\ncolorSpace=Linear\n";
    CHECK(files.write_all(*sidecar.try_value(), std::as_bytes(std::span(linearMeta))).has_value());
    auto linear = cue::load_project_assets(files, fixture.root, &cache);
    CHECK(linear.has_value() && linear.try_value()->materials.size() == 2);
    const auto linearGreen = linear.try_value()->materials.front().texture;
    CHECK(linearGreen && linearGreen != green && linearGreen->data.colorSpace == cue::TextureColorSpace::Linear &&
          linearGreen->data.bytes == green->data.bytes);

    const auto lastGood = cache;
    std::stop_source stop;
    stop.request_stop();
    const auto cancelled = cue::load_project_assets(files, fixture.root, &cache, stop.get_token());
    CHECK(!cancelled.has_value() && cancelled.try_error()->operation == "ResourceManager.cancelled" && cache == lastGood);
    const std::string_view corrupt = "not a PNG";
    CHECK(files.write_all(*png.try_value(), std::as_bytes(std::span(corrupt))).has_value());
    CHECK(!cue::load_project_assets(files, fixture.root, &cache).has_value() && cache == lastGood);
    CHECK(test_dds() == 0);
    return test_cubemap_dds();
}

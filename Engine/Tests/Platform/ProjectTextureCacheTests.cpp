#include <WindowsHost/SceneAssets.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>

#include <Assets/AssetCatalog.h>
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
    std::shared_ptr<const cue::ProjectTextureCache> cache;
    auto first = cue::load_project_assets(files, fixture.root, &cache);
    CHECK(first.has_value() && cache && first.try_value()->materials.size() == 2);
    const auto red = first.try_value()->materials.front().texture;
    CHECK(red && red == first.try_value()->materials.back().texture && red->assetId == k_textureId);
    CHECK(red->data.colorSpace == cue::TextureColorSpace::Srgb && red->data.bytes.size() == 4 &&
          red->data.bytes[0] == std::byte{255} && red->data.bytes[1] == std::byte{0});

    CHECK(write_material(files, *material.try_value(), k_materialId, "0.5,1,1,1"));
    auto recolored = cue::load_project_assets(files, fixture.root, &cache);
    CHECK(recolored.has_value() && recolored.try_value()->materials.size() == 2);
    const auto &materials = recolored.try_value()->materials;
    const auto edited = std::ranges::find(materials, k_materialId, &cue::SceneMaterialDesc::assetId);
    CHECK(edited != materials.end() && edited->baseColor[0] == 0.5f);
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
    return 0;
}

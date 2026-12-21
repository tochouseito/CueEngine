#include <ModelImport/GlbImporter.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Assets/ModelAsset.h>
#include <ModelImport/SceneImporter.h>

#include "../Support/FileSystemProbe.h"
#include "../Support/TemporaryFiles.h"

namespace
{
#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "GLB importer test failed at %d: %s\n", __LINE__, #__VA_ARGS__);                        \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (false)

constexpr char k_redPng[] =
    "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52"
    "\x00\x00\x00\x04\x00\x00\x00\x04\x08\x02\x00\x00\x00\x26\x93\x09"
    "\x29\x00\x00\x00\x10\x49\x44\x41\x54\x78\x9c\x63\xf8\xcf\xc0\x00"
    "\x47\x0c\xc4\x71\x00\xae\x93\x0f\xf1\xd0\x5f\x23\x9e\x00\x00\x00"
    "\x00\x49\x45\x4e\x44\xae\x42\x60\x82";
constexpr char k_greenPng[] =
    "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52"
    "\x00\x00\x00\x04\x00\x00\x00\x04\x08\x02\x00\x00\x00\x26\x93\x09"
    "\x29\x00\x00\x00\x0f\x49\x44\x41\x54\x78\x9c\x63\x60\xf8\xcf\x80"
    "\x40\xc4\x71\x00\x9e\xa3\x0f\xf1\x65\xb7\x64\x08\x00\x00\x00\x00"
    "\x49\x45\x4e\x44\xae\x42\x60\x82";
constexpr char k_bluePng[] =
    "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52"
    "\x00\x00\x00\x04\x00\x00\x00\x04\x08\x02\x00\x00\x00\x26\x93\x09"
    "\x29\x00\x00\x00\x10\x49\x44\x41\x54\x78\x9c\x63\x60\x60\xf8\x8f"
    "\x84\x88\xe2\x00\x00\x8e\xb3\x0f\xf1\xb3\xa3\x2f\x33\x00\x00\x00"
    "\x00\x49\x45\x4e\x44\xae\x42\x60\x82";

/// @brief GLB Header と Accessor をマシンの Endian に依存せず生成する
void append_u32(std::vector<std::byte> &a_data, std::uint32_t a_value)
{
    for (unsigned int shift = 0; shift < 32; shift += 8)
    {
        a_data.push_back(static_cast<std::byte>((a_value >> shift) & 0xffu));
    }
}

/// @brief 自作の三角形と PNG から共有 Mesh、親 Transform、鏡映を持つ GLB を作る
std::vector<std::byte> make_glb(std::string_view a_firstPng, std::string_view a_redFactor = "[1,1,1,1]",
                                std::string_view a_alphaMode = "OPAQUE",
                                std::string_view a_redSurface = ",\"metallicFactor\":0.25,\"roughnessFactor\":0.75",
                                std::string_view a_alphaCutoff = {}, std::string_view a_redMaps = {})
{
    std::vector<std::byte> binary;
    for (const float value : {0.f, 0.f, 0.f, 1.f, 0.f, 1.f, 0.f, 1.f, 0.f,
                              -0.70710678f, 0.f, 0.70710678f, -0.70710678f, 0.f, 0.70710678f,
                              -0.70710678f, 0.f, 0.70710678f, 0.125f, 0.25f, 1.f, 0.f, 0.f, 1.f})
    {
        append_u32(binary, std::bit_cast<std::uint32_t>(value));
    }
    for (const auto index : {0u, 1u, 2u})
    {
        binary.push_back(static_cast<std::byte>(index));
        binary.push_back(std::byte{0});
    }
    // Mesh 頂点は 96 Bytes、Index は 6 Bytes。画像の開始を 4 Bytes に整列する
    binary.resize(104);
    const auto first = std::as_bytes(std::span(a_firstPng));
    binary.insert(binary.end(), first.begin(), first.end());
    binary.resize((binary.size() + 3) & ~std::size_t{3});
    const auto greenOffset = binary.size();
    const auto green = std::as_bytes(std::span(k_greenPng).first<sizeof(k_greenPng) - 1>());
    binary.insert(binary.end(), green.begin(), green.end());
    const auto byteLength = binary.size();
    binary.resize((binary.size() + 3) & ~std::size_t{3});

    std::string json = R"(
{"asset":{"version":"2.0"},
 "scene":0,"scenes":[{"nodes":[0]}],
 "nodes":[{"name":"Parent","translation":[5,2,0],"scale":[2,3,1],"children":[1,2,3]},
          {"name":"Regular","mesh":0,"translation":[1,0,0]},
          {"name":"Mirrored","mesh":0,"translation":[-1,2,0],"scale":[-1,1,1]},
          {"name":"SharedTexture","mesh":1,"translation":[0,-1,0]}],
 "meshes":[{"primitives":[{"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2},"indices":3,"material":0},
                          {"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2},"indices":3,"material":1}]},
           {"primitives":[{"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2},"indices":3,"material":2}]}],
 "materials":[{"name":"Red","alphaMode":")";
    json += a_alphaMode;
    json += '"';
    if (!a_alphaCutoff.empty())
    {
        json += ",\"alphaCutoff\":";
        json += a_alphaCutoff;
    }
    json += a_redMaps;
    json += R"(,"pbrMetallicRoughness":{"baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":0},"baseColorFactor":)";
    json += a_redFactor;
    json += a_redSurface;
    json += R"(}},
              {"name":"Green","pbrMetallicRoughness":{"baseColorTexture":{"index":1}}},
              {"name":"Accent","pbrMetallicRoughness":{"baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":0}}}],
 "textures":[{"source":0},{"source":1}],
 "images":[{"bufferView":4,"mimeType":"image/png"},{"bufferView":5,"mimeType":"image/png"}],
 "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,1]},
              {"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},
              {"bufferView":2,"componentType":5126,"count":3,"type":"VEC2"},
              {"bufferView":3,"componentType":5123,"count":3,"type":"SCALAR","min":[0],"max":[2]}],
 "bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36,"target":34962},
                {"buffer":0,"byteOffset":36,"byteLength":36,"target":34962},
                {"buffer":0,"byteOffset":72,"byteLength":24,"target":34962},
                {"buffer":0,"byteOffset":96,"byteLength":6,"target":34963},
                {"buffer":0,"byteOffset":104,"byteLength":)";
    json += std::to_string(first.size()) + "},{\"buffer\":0,\"byteOffset\":" + std::to_string(greenOffset);
    json += ",\"byteLength\":" + std::to_string(green.size()) + "}],\"buffers\":[{\"byteLength\":";
    json += std::to_string(byteLength) + "}]}";
    json.resize((json.size() + 3) & ~std::size_t{3}, ' ');

    std::vector<std::byte> glb;
    append_u32(glb, 0x46546c67);
    append_u32(glb, 2);
    append_u32(glb, static_cast<std::uint32_t>(28 + json.size() + binary.size()));
    append_u32(glb, static_cast<std::uint32_t>(json.size()));
    append_u32(glb, 0x4e4f534a);
    const auto jsonBytes = std::as_bytes(std::span(json));
    glb.insert(glb.end(), jsonBytes.begin(), jsonBytes.end());
    append_u32(glb, static_cast<std::uint32_t>(binary.size()));
    append_u32(glb, 0x004e4942);
    glb.insert(glb.end(), binary.begin(), binary.end());
    return glb;
}

/// @brief Model の最終公開だけに失敗を注入し、先に作った PNG と依存の回収を検証する
struct FailingModelFile final : cue::tests::FileSystemProbe
{
    using FileSystemProbe::FileSystemProbe;

    /// @brief 新規 Model の公開を拒否する
    cue::Result<void> rename(const cue::Path &a_from, const cue::Path &a_to) override
    {
        return a_to.extension() == ".cuemodel"
            ? cue::Result<void>::failure({cue::ErrorCategory::PlatformFailure, "Probe.model_publish"})
            : FileSystemProbe::rename(a_from, a_to);
    }

    /// @brief 更新済みの Material を戻す経路だけ通し、既存 Model の置換を拒否する
    cue::Result<cue::FileSaveOutcome> replace_file(const cue::Path &a_path, std::span<const std::byte> a_data) override
    {
        return a_path.extension() == ".cuemodel"
            ? cue::Result<cue::FileSaveOutcome>::failure({cue::ErrorCategory::PlatformFailure, "Probe.model_publish"})
            : FileSystemProbe::replace_file(a_path, a_data);
    }
};

/// @brief 比較対象の Material を Catalog の寿命内に借用する
const cue::MaterialAsset *material_for(const cue::AssetCatalog &a_catalog, const cue::ModelAsset &a_model,
                                       std::string_view a_name)
{
    const auto slot = std::ranges::find(a_model.materialSlots, a_name, &cue::ModelMaterialSlot::name);
    if (slot == a_model.materialSlots.end() || !slot->materialAssetId)
    {
        return nullptr;
    }
    const auto material = a_catalog.material(*slot->materialAssetId);
    return material.has_value() ? *material.try_value() : nullptr;
}

/// @brief 親の非等方 Scale と子の負 Scale を適用し、Normal と面の向きが一致することを確認する
int check_geometry(const cue::ModelData &a_model)
{
    using cue::math::float3;
    const auto &meshes = a_model.asset.meshes;
    const auto regular = std::ranges::find(meshes, "Regular", &cue::ModelMesh::name);
    const auto mirrored = std::ranges::find(meshes, "Mirrored", &cue::ModelMesh::name);
    const auto shared = std::ranges::find(meshes, "SharedTexture", &cue::ModelMesh::name);
    CHECK(meshes.size() == 3 && regular != meshes.end() && mirrored != meshes.end() && shared != meshes.end());
    CHECK(regular->submeshes.size() == 2 && mirrored->submeshes.size() == 2 && shared->submeshes.size() == 1);
    CHECK(regular->submeshes[0].materialSlotId == mirrored->submeshes[0].materialSlotId);
    CHECK(regular->submeshes[1].materialSlotId == mirrored->submeshes[1].materialSlotId);
    const auto &geometry = a_model.mesh;
    const auto positions = geometry.positions();
    const auto normals = geometry.normals();
    const auto indices = geometry.indices16();
    CHECK(indices.size() == 15 && normals.size() == positions.size() && geometry.uv0().size() == positions.size());
    const auto regularPositions = positions.subspan(regular->firstVertex, regular->vertexCount);
    const auto mirroredPositions = positions.subspan(mirrored->firstVertex, mirrored->vertexCount);
    const auto origin = std::ranges::find(regularPositions, float3{7, 2, 0});
    CHECK(origin != regularPositions.end() && std::ranges::find(regularPositions, float3{9, 2, 1}) !=
          regularPositions.end());
    CHECK(std::ranges::find(mirroredPositions, float3{3, 8, 0}) != mirroredPositions.end() &&
          std::ranges::find(mirroredPositions, float3{1, 8, 1}) != mirroredPositions.end());
    const auto regularOrigin = regular->firstVertex + static_cast<std::size_t>(origin - regularPositions.begin());
    CHECK((geometry.uv0()[regularOrigin] == cue::math::float2{0.125f, 0.25f}));
    CHECK(std::abs(normals[regularOrigin].x + 0.4472136f) < 0.0001f);

    for (const auto *const section : {&*regular, &*mirrored})
    {
        const auto first = section->submeshes[0].firstIndex;
        const auto one = indices[first];
        const auto two = indices[first + 1];
        const auto three = indices[first + 2];
        const auto edge1 = positions[two] - positions[one];
        const auto edge2 = positions[three] - positions[one];
        CHECK(cue::math::dot(normals[one], cue::math::cross(edge1, edge2)) > 0.0f);
    }
    return 0;
}

/// @brief GLB の MASK と Cutoff を取り込み、再 Import で出典と手動 Override を別々に保持する
int test_masked_material_import()
{
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto &root = fixture.root;
    const auto input = root.join("Masked.glb");
    const auto model = root.join("Masked.glb.cuemodel");
    CHECK(input.has_value() && model.has_value());
    constexpr std::string_view redPng(k_redPng, sizeof(k_redPng) - 1);
    std::size_t next = 0;
    const auto generate = [&]() -> cue::Result<std::string>
    {
        return cue::Result<std::string>::success(
            "1f97a63f-e361-43db-8b8a-" + std::to_string(100000000000ull + ++next));
    };
    CHECK(files.write_all(*input.try_value(), make_glb(redPng, "[1,1,1,0.75]", "MASK")).has_value());
    CHECK(cue::import_glb_model(files, root, *input.try_value(), generate).has_value());
    const auto modelData = cue::read_model_asset(files, *model.try_value());
    const auto initial = cue::AssetCatalog::load(files, root);
    CHECK(modelData.has_value() && initial.has_value());
    const auto *red = material_for(*initial.try_value(), modelData.try_value()->asset, "Red");
    const auto *green = material_for(*initial.try_value(), modelData.try_value()->asset, "Green");
    CHECK(red && green && red->alpha == cue::MaterialAlpha{cue::MaterialAlphaMode::Masked, 0.5f} &&
          red->baseColor[3] == 0.75f && !red->alphaOverride &&
          green->alpha == cue::MaterialAlpha{} && green->baseColor[3] == 1.0f);

    const std::optional<cue::MaterialAlpha> manual{cue::MaterialAlpha{cue::MaterialAlphaMode::Opaque, 0.2f}};
    CHECK(cue::set_material_properties(files, root, red->source, red->baseColor, red->metallicRoughness,
                                       red->metallicRoughnessTexture, &manual).has_value());
    CHECK(files.write_all(*input.try_value(),
                          make_glb(redPng, "[1,1,1,0.25]", "MASK",
                                   ",\"metallicFactor\":0.25,\"roughnessFactor\":0.75", "0.35")).has_value());
    const auto idCount = next;
    CHECK(cue::import_glb_model(files, root, *input.try_value(), generate).has_value() && next == idCount);
    const auto retained = cue::AssetCatalog::load(files, root);
    CHECK(retained.has_value());
    const auto *kept = material_for(*retained.try_value(), modelData.try_value()->asset, "Red");
    CHECK(kept && kept->alpha == cue::MaterialAlpha{cue::MaterialAlphaMode::Masked, 0.35f} &&
          kept->alphaOverride == manual && cue::effective_material_alpha(*kept) == *manual &&
          kept->baseColor[3] == 0.75f);

    CHECK(cue::import_glb_model(files, root, *input.try_value(), generate,
                                cue::ObjMaterialImport::FromSource).has_value());
    const auto refreshed = cue::AssetCatalog::load(files, root);
    CHECK(refreshed.has_value());
    const auto *updated = material_for(*refreshed.try_value(), modelData.try_value()->asset, "Red");
    CHECK(updated && updated->alpha == cue::MaterialAlpha{cue::MaterialAlphaMode::Masked, 0.35f} &&
          updated->alphaOverride == manual && updated->baseColor[3] == 0.25f);

    // OPAQUE は描画時に Alpha を無視するが、再編集に備えて glTF の元係数を保持する
    CHECK(files.write_all(*input.try_value(), make_glb(redPng, "[1,1,1,0.6]", "OPAQUE")).has_value());
    CHECK(cue::import_glb_model(files, root, *input.try_value(), generate,
                                cue::ObjMaterialImport::FromSource).has_value());
    const auto opaque = cue::AssetCatalog::load(files, root);
    CHECK(opaque.has_value());
    const auto *opaqueRed = material_for(*opaque.try_value(), modelData.try_value()->asset, "Red");
    CHECK(opaqueRed && opaqueRed->alpha == cue::MaterialAlpha{} && opaqueRed->baseColor[3] == 0.6f &&
          opaqueRed->alphaOverride == manual);
    CHECK(files.write_all(*input.try_value(), make_glb(redPng, "[1,1,1,0.6]", "BLEND")).has_value());
    CHECK(cue::import_glb_model(files, root, *input.try_value(), generate).has_value());
    const auto blend = cue::AssetCatalog::load(files, root);
    CHECK(blend.has_value());
    const auto *blendedRed = material_for(*blend.try_value(), modelData.try_value()->asset, "Red");
    CHECK(blendedRed && blendedRed->alpha.mode == cue::MaterialAlphaMode::Translucent &&
          blendedRed->baseColor[3] == 0.6f && blendedRed->alphaOverride == manual);

    // 一つの PNG を複数の用途に指定しても、同じ色空間だけで ID を共有する
    constexpr std::string_view maps =
        R"(,"normalTexture":{"index":0,"scale":0.75},"occlusionTexture":{"index":0,"strength":0.25})"
        R"(,"emissiveTexture":{"index":0},"emissiveFactor":[0.25,0.5,1])";
    CHECK(files.write_all(*input.try_value(), make_glb(redPng, "[1,1,1,1]", "OPAQUE", {}, {}, maps)).has_value());
    CHECK(cue::import_glb_model(files, root, *input.try_value(), generate,
                                cue::ObjMaterialImport::FromSource).has_value());
    const auto mapped = cue::AssetCatalog::load(files, root);
    CHECK(mapped.has_value());
    const auto *mappedRed = material_for(*mapped.try_value(), modelData.try_value()->asset, "Red");
    CHECK(mappedRed && mappedRed->surface.normalTexture == mappedRed->metallicRoughnessTexture &&
          mappedRed->surface.occlusionTexture == mappedRed->metallicRoughnessTexture &&
          mappedRed->surface.emissiveTexture == mappedRed->baseColorTexture &&
          mappedRed->surface.normalTexture != mappedRed->surface.emissiveTexture);
    const auto &layers = mappedRed->surface.layers;
    CHECK(layers.emissive == cue::math::float3{0.25f, 0.5f, 1.0f});
    CHECK(layers.normalScale == 0.75f && layers.occlusionStrength == 0.25f);
    CHECK(files.write_all(*input.try_value(), make_glb(redPng, "[1,1,1,1]", "MASK")).has_value());
    CHECK(cue::import_glb_model(files, root, *input.try_value(), generate).has_value());
    const auto remapped = cue::AssetCatalog::load(files, root);
    CHECK(remapped.has_value());
    const auto *retainedRed = material_for(*remapped.try_value(), modelData.try_value()->asset, "Red");
    CHECK(retainedRed && retainedRed->surface == mappedRed->surface);
    return 0;
}
} // namespace

/// @brief 静的 GLB の変換、Texture の共有、編集の保全と失敗時の再試行を検証する
int main()
{
    CHECK(test_masked_material_import() == 0);
    cue::tests::TemporaryFiles fixture;
    CHECK(fixture.isCreated && fixture.files);
    auto &files = *fixture.files;
    const auto &root = fixture.root;
    const auto input = root.join("Panels.glb");
    const auto model = root.join("Panels.glb.cuemodel");
    CHECK(input.has_value() && model.has_value());
    constexpr std::string_view redPng(k_redPng, sizeof(k_redPng) - 1);
    constexpr std::string_view bluePng(k_bluePng, sizeof(k_bluePng) - 1);
    std::size_t next = 0;
    const auto generate = [&]() -> cue::Result<std::string>
    {
        return cue::Result<std::string>::success(
            "1f97a63f-e361-43db-8b8a-" + std::to_string(100000000000ull + ++next));
    };
    auto glb = make_glb(redPng);
    CHECK(files.write_all(*input.try_value(), std::span(glb).first(12)).has_value());
    CHECK(!cue::import_glb_model(files, root, *input.try_value(), generate).has_value());
    CHECK(files.write_all(*input.try_value(), glb).has_value());
    FailingModelFile failing(files);
    const auto denied = cue::import_glb_model(failing, root, *input.try_value(), generate);
    if (denied.try_error() && denied.try_error()->operation != "Probe.model_publish")
    {
        std::fprintf(stderr, "Expected publish failure: %s\n", denied.try_error()->operation.c_str());
    }
    CHECK(!denied.has_value() && denied.try_error()->operation == "Probe.model_publish");
    const auto cleaned = cue::AssetCatalog::load(files, root);
    CHECK(cleaned.has_value() && cleaned.try_value()->models().empty() && cleaned.try_value()->materials().empty() &&
          cleaned.try_value()->textures().empty());
    const auto cleanedFiles = files.list_directory(root);
    CHECK(cleanedFiles.has_value() && cleanedFiles.try_value()->size() == 1);

    const auto imported = cue::import_glb_model(files, root, *input.try_value(), generate);
    CHECK(imported.has_value());
    const auto data = cue::read_model_asset(files, *model.try_value());
    CHECK(data.has_value() && check_geometry(*data.try_value()) == 0);
    const auto &asset = data.try_value()->asset;
    const auto catalog = cue::AssetCatalog::load(files, root);
    CHECK(catalog.has_value() && catalog.try_value()->models().size() == 1 &&
          catalog.try_value()->materials().size() == 3 && catalog.try_value()->textures().size() == 3);
    const auto *red = material_for(*catalog.try_value(), asset, "Red");
    const auto *accent = material_for(*catalog.try_value(), asset, "Accent");
    const auto *green = material_for(*catalog.try_value(), asset, "Green");
    CHECK(red && accent && green && red->assetId != accent->assetId);
    CHECK(red->metallicRoughness == cue::MetallicRoughness{0.25f, 0.75f});
    CHECK(accent->metallicRoughness == cue::MetallicRoughness{1.0f, 1.0f});
    CHECK(red->baseColorTexture && green->baseColorTexture && red->baseColorTexture == accent->baseColorTexture &&
          red->baseColorTexture != green->baseColorTexture);
    CHECK(red->metallicRoughnessTexture && red->metallicRoughnessTexture == accent->metallicRoughnessTexture &&
          red->metallicRoughnessTexture != red->baseColorTexture && !green->metallicRoughnessTexture);
    const auto texture = catalog.try_value()->texture(*red->baseColorTexture);
    const auto map = catalog.try_value()->texture(*red->metallicRoughnessTexture);
    CHECK(texture.has_value() && (*texture.try_value())->colorSpace == cue::TextureColorSpace::Srgb);
    CHECK(map.has_value() && (*map.try_value())->colorSpace == cue::TextureColorSpace::Linear);
    const auto extracted = files.read_all((*texture.try_value())->source);
    CHECK(extracted.has_value() && std::ranges::equal(*extracted.try_value(), std::as_bytes(std::span(redPng))));

    constexpr std::array editedColor{0.25f, 0.5f, 0.75f, 1.0f};
    constexpr std::array sourceColor{0.5f, 0.75f, 1.0f, 1.0f};
    constexpr cue::MetallicRoughness editedSurface{0.125f, 0.375f};
    constexpr cue::MetallicRoughness sourceSurface{0.5f, 0.25f};
    CHECK(cue::set_material_properties(files, root, red->source, editedColor, editedSurface).has_value());
    const auto revised = make_glb(bluePng, "[0.5,0.75,1,1]", "OPAQUE",
                                  ",\"metallicFactor\":0.5,\"roughnessFactor\":0.25");
    CHECK(files.write_all(*input.try_value(), revised).has_value());
    const auto idCount = next;
    const auto repeated = cue::import_glb_model(files, root, *input.try_value(), generate);
    CHECK(repeated.has_value() && repeated.try_value()->meshId == asset.assetId && next == idCount);
    const auto repeatedData = cue::read_model_asset(files, *model.try_value());
    CHECK(repeatedData.has_value() && repeatedData.try_value()->asset.materialSlots == asset.materialSlots);
    const auto repeatCatalog = cue::AssetCatalog::load(files, root);
    CHECK(repeatCatalog.has_value() && repeatCatalog.try_value()->textures().size() == 3);
    const auto *kept = material_for(*repeatCatalog.try_value(), asset, "Red");
    CHECK(kept && kept->baseColor == editedColor && kept->baseColorTexture == red->baseColorTexture &&
          kept->metallicRoughness == editedSurface && kept->metallicRoughnessTexture == red->metallicRoughnessTexture);
    const auto oldFiles = files.list_directory(root);
    CHECK(oldFiles.has_value());

    const auto rejected = cue::import_glb_model(failing, root, *input.try_value(), generate,
                                                cue::ObjMaterialImport::FromSource);
    CHECK(!rejected.has_value() && rejected.try_error()->operation == "Probe.model_publish");
    const auto rolledBack = cue::AssetCatalog::load(files, root);
    CHECK(rolledBack.has_value() && rolledBack.try_value()->textures().size() == 3);
    const auto *restored = material_for(*rolledBack.try_value(), asset, "Red");
    CHECK(restored && restored->baseColor == editedColor && restored->baseColorTexture == red->baseColorTexture &&
          restored->metallicRoughness == editedSurface &&
          restored->metallicRoughnessTexture == red->metallicRoughnessTexture);
    const auto restoredFiles = files.list_directory(root);
    CHECK(restoredFiles.has_value() && restoredFiles.try_value()->size() == oldFiles.try_value()->size());

    CHECK(cue::import_glb_model(files, root, *input.try_value(), generate,
                                cue::ObjMaterialImport::FromSource).has_value());
    const auto updated = cue::AssetCatalog::load(files, root);
    CHECK(updated.has_value() && updated.try_value()->models().size() == 1 &&
          updated.try_value()->models().front().materialSlots == asset.materialSlots);
    const auto *fresh = material_for(*updated.try_value(), asset, "Red");
    const auto *freshAccent = material_for(*updated.try_value(), asset, "Accent");
    CHECK(fresh && freshAccent && fresh->baseColor == sourceColor && fresh->metallicRoughness == sourceSurface &&
          fresh->baseColorTexture &&
          fresh->baseColorTexture != red->baseColorTexture && fresh->baseColorTexture == freshAccent->baseColorTexture);
    CHECK(fresh->metallicRoughnessTexture && fresh->metallicRoughnessTexture != red->metallicRoughnessTexture &&
          fresh->metallicRoughnessTexture == freshAccent->metallicRoughnessTexture &&
          fresh->metallicRoughnessTexture != fresh->baseColorTexture);
    const auto updatedMap = updated.try_value()->texture(*fresh->metallicRoughnessTexture);
    CHECK(updatedMap.has_value() && (*updatedMap.try_value())->colorSpace == cue::TextureColorSpace::Linear);
    const auto updatedMapBytes = files.read_all((*updatedMap.try_value())->source);
    CHECK(updatedMapBytes.has_value() &&
          std::ranges::equal(*updatedMapBytes.try_value(), std::as_bytes(std::span(bluePng))));

    // 分割された各 Instance が共通座標と正しい Winding を維持し、同じ元 Material を共有する
    cue::ModelSceneImportBudget budget;
    budget.maxPartIndices = 3;
    const auto scene = cue::import_model_scene(files, root, *input.try_value(), generate, budget);
    CHECK(scene.has_value() && scene.try_value()->parts.size() == 5);
    const auto sceneCatalog = cue::AssetCatalog::load(files, root);
    CHECK(sceneCatalog.has_value() && sceneCatalog.try_value()->textures().size() == updated.try_value()->textures().size());
    bool sawRegular = false;
    bool sawMirrored = false;
    for (const auto &part : scene.try_value()->parts)
    {
        const auto partAsset = sceneCatalog.try_value()->model(part.meshId);
        CHECK(partAsset.has_value());
        const auto partModel = cue::read_model_asset(files, (*partAsset.try_value())->source);
        CHECK(partModel.has_value());
        const auto &mesh = partModel.try_value()->mesh;
        const auto positions = mesh.positions();
        CHECK(positions.size() == 3 && mesh.indices16().size() == 3);
        const auto first = mesh.indices16()[0];
        const auto second = mesh.indices16()[1];
        const auto third = mesh.indices16()[2];
        CHECK(cue::math::dot(mesh.normals()[first],
                            cue::math::cross(positions[second] - positions[first],
                                             positions[third] - positions[first])) > 0.0f);
        sawRegular = sawRegular || std::ranges::find(positions, cue::math::float3{7, 2, 0}) != positions.end();
        sawMirrored = sawMirrored || std::ranges::find(positions, cue::math::float3{3, 8, 0}) != positions.end();
    }
    CHECK(sawRegular && sawMirrored);
    return 0;
}

#include "GlbSource.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <system_error>
#include <utility>

#include <assimp/GltfMaterial.h>
#include <assimp/Importer.hpp>
#include <assimp/MemoryIOWrapper.h>
#include <assimp/commonMetaData.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <Assets/TextureData.h>
#include <Foundation/Utf8.h>

namespace cue::detail
{
namespace
{
constexpr std::string_view k_inputName = "CueModel.glb";
constexpr auto k_glbMagic = 0x46546c67u;
constexpr auto k_jsonChunk = 0x4e4f534au;
constexpr auto k_binaryChunk = 0x004e4942u;
constexpr std::size_t k_headerBytes = 12;
constexpr std::size_t k_chunkHeaderBytes = 8;
constexpr std::uint64_t k_maxDecodedPngBytes = 64u * 1024u * 1024u;

/// @brief GLB の固定幅 Header を Host の Byte Order に依存せず読む
std::uint32_t read_little_u32(std::span<const std::byte> a_bytes) noexcept
{
    return std::to_integer<std::uint32_t>(a_bytes[0]) | (std::to_integer<std::uint32_t>(a_bytes[1]) << 8) |
           (std::to_integer<std::uint32_t>(a_bytes[2]) << 16) | (std::to_integer<std::uint32_t>(a_bytes[3]) << 24);
}

/// @brief PNG の固定幅 Header を Host の Byte Order に依存せず読む
std::uint32_t read_big_u32(std::span<const std::byte> a_bytes) noexcept
{
    return (std::to_integer<std::uint32_t>(a_bytes[0]) << 24) | (std::to_integer<std::uint32_t>(a_bytes[1]) << 16) |
           (std::to_integer<std::uint32_t>(a_bytes[2]) << 8) | std::to_integer<std::uint32_t>(a_bytes[3]);
}

/// @brief 読み込む前に GLB 2.0 と Chunk 境界を検証し、未知 Chunk は既知 Chunk の順序に含めない
bool has_valid_glb_layout(std::span<const std::byte> a_bytes) noexcept
{
    if (a_bytes.size() < k_headerBytes + k_chunkHeaderBytes || read_little_u32(a_bytes) != k_glbMagic ||
        read_little_u32(a_bytes.subspan(4)) != 2 || read_little_u32(a_bytes.subspan(8)) != a_bytes.size())
    {
        return false;
    }
    auto chunks = a_bytes.subspan(k_headerBytes);
    if (read_little_u32(chunks.subspan(4)) != k_jsonChunk || read_little_u32(chunks) == 0)
    {
        return false;
    }
    bool hasJson = false;
    bool hasBinary = false;
    while (chunks.size() >= k_chunkHeaderBytes)
    {
        const auto size = read_little_u32(chunks);
        const auto type = read_little_u32(chunks.subspan(4));
        if (size > chunks.size() - k_chunkHeaderBytes || size % 4 != 0 || (type == k_jsonChunk && hasJson) ||
            (type == k_binaryChunk && hasBinary))
        {
            return false;
        }
        hasJson |= type == k_jsonChunk;
        hasBinary |= type == k_binaryChunk;
        chunks = chunks.subspan(k_chunkHeaderBytes + size);
    }
    return chunks.empty();
}

/// @brief Assimp が開く仮想 File を単一の GLB に絞り、外部参照を OS の FileSystem へ渡さない
class GlbInput final : public Assimp::IOSystem
{
  public:
    /// @brief Asset の Byte 列を Assimp の読み込み中だけ借りる
    explicit GlbInput(std::span<const std::byte> a_bytes) noexcept : m_bytes(a_bytes)
    {
    }

    /// @brief Assimp が既定 Importer や外部依存を探すときも、入力 GLB だけを公開する
    bool Exists(const char *a_path) const override
    {
        return a_path && a_path == k_inputName && !m_bytes.empty();
    }

    /// @brief 仮想 Path に使う区切りを固定する
    char getOsSeparator() const override
    {
        return '/';
    }

    /// @brief Read 専用 Stream の所有を Assimp へ移す。GLB 以外を要求した事実も保持する
    Assimp::IOStream *Open(const char *a_path, const char *a_mode) override
    {
        if (!Exists(a_path))
        {
            m_hasExternalRead = true;
            return nullptr;
        }
        if (!a_mode || (std::string_view(a_mode) != "rb" && std::string_view(a_mode) != "r"))
        {
            return nullptr;
        }
        return std::make_unique<Assimp::MemoryIOStream>(reinterpret_cast<const std::uint8_t *>(m_bytes.data()),
                                                        m_bytes.size()).release();
    }

    /// @brief Assimp から Stream の所有を受け取り、通常の解放経路と同じ寿命にする
    void Close(Assimp::IOStream *a_stream) override
    {
        const std::unique_ptr<Assimp::IOStream> stream(a_stream);
    }

    /// @brief Scene の所有だけを Importer に残し、呼出側の Byte 列への借用を外す
    bool finish() noexcept
    {
        m_bytes = {};
        return !m_hasExternalRead;
    }

  private:
    std::span<const std::byte> m_bytes;
    bool m_hasExternalRead = false;
};

/// @brief Assimp の表示名を固定長 Buffer に取得し、Slot の突合中に余分な動的確保を行わない
aiString material_name(const aiMaterial &a_material)
{
    aiString name;
    if (a_material.Get(AI_MATKEY_NAME, name) != AI_SUCCESS)
    {
        return {};
    }
    return name;
}

/// @brief PNG の主要 Chunk と寸法を確認し、Texture Decoder へ渡せる範囲に限定する
bool has_valid_png_layout(std::span<const std::byte> a_png) noexcept
{
    constexpr unsigned char signature[] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    constexpr std::uint32_t header = 0x49484452;
    constexpr std::uint32_t image = 0x49444154;
    constexpr std::uint32_t end = 0x49454e44;
    constexpr std::size_t chunkOverhead = 12; // Length・Type・CRC
    if (a_png.size() < sizeof(signature) + chunkOverhead + 13 ||
        std::memcmp(a_png.data(), signature, sizeof(signature)) != 0)
    {
        return false;
    }
    auto chunks = a_png.subspan(sizeof(signature));
    if (read_big_u32(chunks) != 13 || read_big_u32(chunks.subspan(4)) != header)
    {
        return false;
    }
    const auto width = read_big_u32(chunks.subspan(8));
    const auto height = read_big_u32(chunks.subspan(12));
    if (width == 0 || height == 0 || width > k_textureDimensionLimit || height > k_textureDimensionLimit ||
        std::uint64_t{width} * height * 4 > k_maxDecodedPngBytes)
    {
        return false;
    }

    bool hasImage = false;
    chunks = chunks.subspan(chunkOverhead + 13);
    while (chunks.size() >= chunkOverhead)
    {
        const auto size = read_big_u32(chunks);
        const auto type = read_big_u32(chunks.subspan(4));
        if (size > chunks.size() - chunkOverhead || type == header)
        {
            return false;
        }
        if (type == end)
        {
            return hasImage && size == 0 && chunks.size() == chunkOverhead;
        }
        hasImage |= type == image && size != 0;
        chunks = chunks.subspan(chunkOverhead + size);
    }
    return false;
}
} // namespace

Result<const aiScene *> open_glb(Assimp::Importer &a_importer, std::span<const std::byte> a_bytes)
{
    using sceneResult = Result<const aiScene *>;
    if (!has_valid_glb_layout(a_bytes))
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "GlbSource.container"});
    }
    auto input = std::make_unique<GlbInput>(a_bytes);
    auto *borrowed = input.get();
    a_importer.SetIOHandler(input.release());
    // Assimp の glTF Importer が反転させる V を戻し、CueEngine の画像と同じ上原点に揃える
    constexpr unsigned int flags = aiProcess_Triangulate | aiProcess_JoinIdenticalVertices | aiProcess_GenNormals |
                                   aiProcess_FlipUVs | aiProcess_ValidateDataStructure;
    const auto *scene = a_importer.ReadFile(k_inputName.data(), flags);
    if (!borrowed->finish())
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "GlbSource.external_file"});
    }
    if (!scene || !scene->mRootNode || !scene->HasMeshes() || !scene->HasMaterials())
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument,
                                     std::string("GlbSource.read:") + a_importer.GetErrorString()});
    }
    aiString version;
    if (!scene->mMetaData || !scene->mMetaData->Get(AI_METADATA_SOURCE_FORMAT_VERSION, version) ||
        std::string_view(version.C_Str(), version.length) != "2.0")
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "GlbSource.asset_version"});
    }
    if (scene->HasAnimations() || std::ranges::any_of(std::span(scene->mMeshes, scene->mNumMeshes),
        [](const aiMesh *a_mesh) { return !a_mesh || a_mesh->HasBones() || a_mesh->mNumAnimMeshes != 0; }))
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "GlbSource.static_required"});
    }
    return sceneResult::success(scene);
}

namespace
{
/// @brief 指定した役割の UV0 用画像を取得し、外部 URI や PNG 以外の画像を拒否する
Result<std::span<const std::byte>> read_embedded_png(const aiScene &a_scene, const aiMaterial &a_material,
                                                   aiTextureType a_type, unsigned int a_index)
{
    using PngResult = Result<std::span<const std::byte>>;
    if (a_material.GetTextureCount(a_type) <= a_index)
    {
        return PngResult::success({});
    }
    aiString reference;
    unsigned int uvIndex = 0;
    aiUVTransform uvTransform;
    if (a_material.GetTexture(a_type, a_index, &reference, nullptr, &uvIndex) != AI_SUCCESS ||
        uvIndex != 0 || a_material.Get(AI_MATKEY_UVTRANSFORM(a_type, a_index), uvTransform) == AI_SUCCESS)
    {
        const char *operation = a_type == aiTextureType_BASE_COLOR ? "GlbSource.base_color_uv"
                                                                   : "GlbSource.metallic_roughness_uv";
        return PngResult::failure({ErrorCategory::InvalidArgument, operation});
    }

    // 内部 Image Index だけを受理し、名前の一致で外部 Image を代用させない
    const std::string_view uri(reference.C_Str(), reference.length);
    unsigned int textureIndex = 0;
    if (!uri.starts_with('*'))
    {
        return PngResult::failure({ErrorCategory::InvalidArgument, "GlbSource.embedded_image_required"});
    }
    const auto last = uri.data() + uri.size();
    const auto parsed = std::from_chars(uri.data() + 1, last, textureIndex);
    if (parsed.ec != std::errc{} || parsed.ptr != last || textureIndex >= a_scene.mNumTextures || !a_scene.mTextures)
    {
        return PngResult::failure({ErrorCategory::InvalidArgument, "GlbSource.embedded_image_index"});
    }
    const auto *texture = a_scene.mTextures[textureIndex];
    if (!texture || texture->mHeight != 0 || !texture->pcData)
    {
        return PngResult::failure({ErrorCategory::InvalidArgument, "GlbSource.embedded_png_required"});
    }
    const std::span png(reinterpret_cast<const std::byte *>(texture->pcData), texture->mWidth);
    if (!has_valid_png_layout(png))
    {
        return PngResult::failure({ErrorCategory::InvalidArgument, "GlbSource.embedded_png_required"});
    }
    return PngResult::success(png);
}
} // namespace

Result<GlbMaterial> read_glb_material(const aiScene &a_scene, unsigned int a_materialIndex)
{
    using materialResult = Result<GlbMaterial>;
    if (a_materialIndex >= a_scene.mNumMaterials || !a_scene.mMaterials[a_materialIndex])
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.material_index"});
    }
    const auto &material = *a_scene.mMaterials[a_materialIndex];
    const auto label = material_name(material);
    const std::string_view name(label.C_Str(), label.length);
    if (!is_valid_utf8_text(name))
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.material_name"});
    }
    aiString alphaMode;
    if (material.Get(AI_MATKEY_GLTF_ALPHAMODE, alphaMode) == AI_SUCCESS &&
        std::string_view(alphaMode.C_Str(), alphaMode.length) != "OPAQUE")
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.opaque_material_required"});
    }

    // 重複しない Material 名は元 File の Material の並びが変わっても同じ Slot を維持する
    const bool hasUniqueName = !name.empty() && std::ranges::none_of(
        std::span(a_scene.mMaterials, a_scene.mNumMaterials), [&](const aiMaterial *a_other)
        { return a_other && a_other != &material && material_name(*a_other) == label; });
    auto key = hasUniqueName ? "glb:name:" + std::string(name) : "glb:index:" + std::to_string(a_materialIndex);
    auto displayName = name.empty() ? "Material " + std::to_string(a_materialIndex + 1) : std::string(name);

    aiColor4D factor(1, 1, 1, 1);
    material.Get(AI_MATKEY_BASE_COLOR, factor);
    // glTF の OPAQUE では入力色と Texture の Alpha を描画時に使わない
    const std::array<float, 4> color = {factor.r, factor.g, factor.b, 1.0f};
    if (!std::ranges::all_of(color, [](float a_value) { return std::isfinite(a_value) && a_value >= 0 && a_value <= 1; }))
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.base_color"});
    }
    // 係数を省略した glTF Material にも仕様上の既定値を割り当てる
    MetallicRoughness values{1.0f, 1.0f};
    material.Get(AI_MATKEY_METALLIC_FACTOR, values.metallic);
    material.Get(AI_MATKEY_ROUGHNESS_FACTOR, values.roughness);
    if (!is_valid_metallic_roughness(values))
    {
        return materialResult::failure({ErrorCategory::InvalidArgument, "GlbSource.metallic_roughness"});
    }
    const auto baseColor = read_embedded_png(a_scene, material, aiTextureType_BASE_COLOR, 0);
    if (!baseColor.has_value())
    {
        return materialResult::failure(*baseColor.try_error());
    }
    const auto map = read_embedded_png(a_scene, material, AI_MATKEY_GLTF_PBRMETALLICROUGHNESS_METALLICROUGHNESS_TEXTURE);
    if (!map.has_value())
    {
        return materialResult::failure(*map.try_error());
    }
    return materialResult::success(
        {std::move(key), std::move(displayName), color, *baseColor.try_value(), values, *map.try_value()});
}
} // namespace cue::detail

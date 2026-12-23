#include <ModelImport/ObjImporter.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <assimp/Importer.hpp>
#include <assimp/MemoryIOWrapper.h>
#include <assimp/config.h>
#include <assimp/material.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <Assets/AssetCatalog.h>
#include <Assets/MeshOptimization.h>
#include <Assets/ModelAsset.h>
#include <Assets/TextureData.h>
#include <Foundation/Utf8.h>
#include <ModelImport/AnimationRetarget.h>
#include <ModelImport/GlbImporter.h>
#include <ModelImport/SceneImporter.h>
#include <Platform/FileSystem.h>

#include "GlbSkin.h"
#include "GlbSource.h"

namespace cue
{
namespace
{
constexpr std::size_t k_maxModelSourceBytes = 64 * 1024 * 1024;
constexpr std::size_t k_maxTextureSourceBytes = 64 * 1024 * 1024;
constexpr std::size_t k_maxMtlBytes = 1024 * 1024;
constexpr std::size_t k_maxMaterialBytes = 4096;
constexpr std::size_t k_maxVertices = 1'000'000;
constexpr std::size_t k_maxIndices = 3'000'000;
constexpr std::size_t k_maxSceneMaterials = 4096;
constexpr std::size_t k_maxPartMeshes = 2048;
constexpr std::size_t k_maxSceneNodes = 262'144;
constexpr std::size_t k_maxModelBytes = 64 * 1024 * 1024;

/// @brief Content の拡張子は Windows 上でも ASCII の大文字小文字を区別しない
bool has_extension(const Path &a_path, std::string_view a_extension)
{
    return std::ranges::equal(a_path.extension(), a_extension, [](char a_actual, char a_expected)
    {
        return a_actual == a_expected ||
               (a_actual >= 'A' && a_actual <= 'Z' && a_actual - 'A' + 'a' == a_expected);
    });
}

/// @brief 正規化済み Path を Content 内の実ファイルに限定し、親 Link も拒否する
Result<FileInfo> inspect_source(IFileSystem &a_files, const Path &a_root, const Path &a_path)
{
    const auto &root = a_root.utf8();
    const auto prefix = root.ends_with('/') ? root : root + '/';
    const auto &path = a_path.utf8();
    if (!a_root.is_absolute() || !a_path.is_absolute() || !path.starts_with(prefix) || path.size() == prefix.size() ||
        path.find(':', prefix.size()) != std::string::npos)
    {
        return Result<FileInfo>::failure({ErrorCategory::InvalidArgument, "ObjImporter.outside_content:" + path});
    }
    for (auto parent = a_path.parent();; parent = parent.parent())
    {
        auto info = a_files.stat(parent);
        if (!info.has_value())
        {
            return Result<FileInfo>::failure(*info.try_error());
        }
        const auto &value = *info.try_value();
        if (!value || value->type != FileType::Directory)
            return Result<FileInfo>::failure(
                {ErrorCategory::InvalidArgument, "ObjImporter.directory:" + parent.utf8()});
        if (parent.utf8() == root)
        {
            break;
        }
    }
    auto found = a_files.stat(a_path);
    if (!found.has_value())
    {
        return Result<FileInfo>::failure(*found.try_error());
    }
    const auto &info = *found.try_value();
    if (!info || info->type != FileType::Regular)
    {
        return Result<FileInfo>::failure({ErrorCategory::InvalidArgument, "ObjImporter.missing_source:" + path});
    }
    return Result<FileInfo>::success(*info);
}

/// @brief Assimp が Stream を閉じるまで、上限付きで読んだファイルの Bytes を保持する
class ObjInput final : public Assimp::MemoryIOStream
{
  public:
    /// @brief Buffer の所有権を移し、基底 Stream には移動後も同じ位置を借りさせる
    explicit ObjInput(std::vector<std::byte> a_bytes)
        : Assimp::MemoryIOStream(reinterpret_cast<const std::uint8_t *>(a_bytes.data()), a_bytes.size()),
          m_bytes(std::move(a_bytes))
    {
    }

  private:
    std::vector<std::byte> m_bytes;
};

/// @brief Assimp に入力 OBJ と Content 内の MTL だけを公開する読み取り専用 FileSystem
class ObjIo final : public Assimp::IOSystem
{
  public:
    /// @brief Importer の寿命中だけ Project FileSystem と Path を借りる
    ObjIo(IFileSystem &a_files, const Path &a_root, const Path &a_source,
          std::size_t a_maxSourceBytes = k_maxModelSourceBytes, bool a_acceptMultipleLibraries = false)
        : m_files(a_files), m_root(a_root), m_source(a_source), m_maxSourceBytes(a_maxSourceBytes),
          m_acceptMultipleLibraries(a_acceptMultipleLibraries)
    {
    }

    /// @brief Assimp の拡張子判定で参照される Path が読み込み対象か調べる
    bool Exists(const char *a_path) const override
    {
        auto path = resolve(a_path);
        return path.has_value() && inspect_source(m_files, m_root, *path.try_value()).has_value();
    }

    /// @brief 正規化した Project Path と同じ区切りを Assimp に返す
    char getOsSeparator() const override
    {
        return '/';
    }

    /// @brief 元 Model と MTL を読み取る。Assimp が依存の欠落を復帰扱いにしても Error を保持する
    Assimp::IOStream *Open(const char *a_path, const char *a_mode) override
    {
        if (!a_mode || (std::string_view(a_mode) != "rb" && std::string_view(a_mode) != "r" &&
                        std::string_view(a_mode) != "rt"))
            return nullptr;
        auto resolved = resolve(a_path);
        if (!resolved.has_value())
        {
            return fail(*resolved.try_error());
        }
        const auto &path = *resolved.try_value();
        auto info = inspect_source(m_files, m_root, path);
        if (!info.has_value())
        {
            return fail(*info.try_error());
        }
        const bool isMaterial = path.utf8() != m_source.utf8();
        if (!isMaterial)
        {
            if (info.try_value()->size > m_maxSourceBytes)
            {
                return fail({ErrorCategory::InvalidArgument, "ObjImporter.source_budget"});
            }
            auto bytes = m_files.read_all(path, m_maxSourceBytes);
            if (!bytes.has_value())
            {
                return fail(*bytes.try_error());
            }
            return std::make_unique<ObjInput>(bytes.take_value()).release();
        }
        if (!m_acceptMultipleLibraries && m_materialPath && m_materialPath->utf8() != path.utf8())
        {
            return fail({ErrorCategory::InvalidArgument, "ObjImporter.multiple_material_libraries"});
        }

        // Exporter が各 Object に同じ mtllib を書く場合も、固有 File だけを予算に含める
        auto library = m_materialLibraries.find(path.utf8());
        if (library == m_materialLibraries.end())
        {
            constexpr std::size_t k_maxMtlTotal = 16 * k_maxMtlBytes;
            const auto remaining = k_maxMtlTotal - m_materialBytes;
            if (info.try_value()->size > remaining)
            {
                return fail({ErrorCategory::InvalidArgument, "SceneImporter.material_library_budget"});
            }
            auto bytes = m_files.read_all(path, (std::min)(remaining, k_maxMtlBytes));
            if (!bytes.has_value())
            {
                return fail(*bytes.try_error());
            }
            m_materialBytes += bytes.try_value()->size();
            library = m_materialLibraries.try_emplace(path.utf8(), bytes.take_value()).first;
        }
        m_materialPath = path;
        // Stream ごとに Cursor を分け、MTL の Byte 列は ObjIo の破棄まで保持する
        const auto &bytes = library->second;
        return std::make_unique<Assimp::MemoryIOStream>(reinterpret_cast<const std::uint8_t *>(bytes.data()),
                                                        bytes.size()).release();
    }

    /// @brief Assimp API に渡した Stream の所有権を受け取り解放する
    void Close(Assimp::IOStream *a_stream) override
    {
        const std::unique_ptr<Assimp::IOStream> owned(a_stream);
    }

    /// @brief Assimp が開いた MTL と最初の FileSystem エラーを Importer の破棄まで借りる
    [[nodiscard]] const std::optional<Path> &material_path() const noexcept
    {
        return m_materialPath;
    }
    /// @brief Assimp の既定 Material へのフォールバックで失われる参照エラーを返す
    [[nodiscard]] const std::optional<Error> &error() const noexcept
    {
        return m_error;
    }

  private:
    /// @brief 相対 Path は OBJ の Directory を基準として解決する
    Result<Path> resolve(const char *a_value) const
    {
        if (!a_value)
        {
            return Result<Path>::failure({ErrorCategory::InvalidArgument, "ObjImporter.input_path"});
        }
        auto path = m_source.parent().join(a_value);
        if (path.has_value() && path.try_value()->utf8() != m_source.utf8() &&
            !has_extension(*path.try_value(), ".mtl"))
        {
            return Result<Path>::failure({ErrorCategory::InvalidArgument, "ObjImporter.input_type:" +
                                                                             path.try_value()->utf8()});
        }
        return path;
    }

    /// @brief 参照先の不足を診断に残し Stream の生成を拒否する
    Assimp::IOStream *fail(Error a_error)
    {
        if (!m_error)
        {
            m_error = std::move(a_error);
        }
        return nullptr;
    }

    IFileSystem &m_files;
    const Path &m_root;
    const Path &m_source;
    std::size_t m_maxSourceBytes;
    bool m_acceptMultipleLibraries;
    std::size_t m_materialBytes = 0;
    std::map<std::string, std::vector<std::byte>, std::less<>> m_materialLibraries;
    std::optional<Path> m_materialPath;
    std::optional<Error> m_error;
};

/// @brief 元 Material と、これを使うすべての SubMesh の UV 有無を持つ
struct SourceMaterial final
{
    std::string id;
    std::string name;
    std::array<float, 4> baseColor;
    std::optional<Path> externalTexture;
    bool hasUv = true;
    std::span<const std::byte> embeddedPng;
    std::optional<MetallicRoughness> metallicRoughness;
    std::span<const std::byte> metallicRoughnessPng;
    // OBJ/MTL に Alpha の出典はなく、GLB のみ元の透過モードを持つ
    std::optional<MaterialAlpha> alpha;
    std::optional<detail::GlbSurface> surface;

    /// @brief 参照のある 2D Map は全て同じ UV0 を必要とする
    [[nodiscard]] bool requires_uv() const noexcept
    {
        return externalTexture || !embeddedPng.empty() || !metallicRoughnessPng.empty() ||
               (surface && (!surface->normal.empty() || !surface->emissive.empty() || !surface->occlusion.empty()));
    }
};

/// @brief Model の Geometry と Material の対応を保持し、GLB の PNG だけ Importer から借りる
struct SourceGeometry final
{
    MeshData mesh;
    std::vector<ModelMesh> meshes;
    std::vector<SourceMaterial> materials;
};

/// @brief OBJ の MTL と FBX の外部 Texture を Content の範囲内で解決する
Result<std::optional<Path>> resolve_texture(IFileSystem &a_files, const Path &a_root, const Path &a_obj,
                                           const ObjIo &a_io, const aiMaterial &a_material, bool a_isFbx)
{
    using TextureResult = Result<std::optional<Path>>;
    const auto role = a_isFbx && a_material.GetTextureCount(aiTextureType_BASE_COLOR) != 0
        ? aiTextureType_BASE_COLOR : aiTextureType_DIFFUSE;
    const auto count = a_material.GetTextureCount(role);
    if (count == 0)
    {
        return TextureResult::success(std::nullopt);
    }
    aiString name;
    unsigned int uvIndex = 0;
    if (a_material.GetTexture(role, 0, &name, nullptr, &uvIndex) != AI_SUCCESS ||
        (a_isFbx && (count != 1 || uvIndex != 0)))
    {
        return TextureResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.base_color_texture"});
    }
    if (!a_isFbx && !a_io.material_path())
    {
        return TextureResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.texture_without_mtl"});
    }
    auto relative = Path::create(name.C_Str());
    if (!relative.has_value() || relative.try_value()->is_absolute() ||
        (!has_extension(*relative.try_value(), ".png") && !(a_isFbx && has_extension(*relative.try_value(), ".dds"))))
    {
        return TextureResult::failure({ErrorCategory::InvalidArgument, a_isFbx
            ? "SceneImporter.relative_png_or_dds_required:" + std::string(name.C_Str())
            : "ObjImporter.relative_png_required"});
    }
    auto joined = a_obj.parent().join(*relative.try_value());
    if (!joined.has_value())
    {
        return TextureResult::failure(*joined.try_error());
    }
    auto info = inspect_source(a_files, a_root, *joined.try_value());
    if (!info.has_value())
    {
        return TextureResult::failure(*info.try_error());
    }
    if (info.try_value()->size == 0 || info.try_value()->size > k_maxTextureSourceBytes)
    {
        return TextureResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.texture_size"});
    }
    return TextureResult::success(joined.take_value());
}

/// @brief Scope と元の名前から読み込み順に依存しない UUID を作る
std::string stable_id(std::string_view a_scope, std::string_view a_name)
{
    constexpr std::uint64_t k_prime = 1099511628211ull;
    constexpr std::uint64_t k_offset = 14695981039346656037ull;
    std::uint64_t first = k_offset;
    std::uint64_t second = k_offset;
    for (const auto ch : a_scope)
    {
        first = (first ^ static_cast<unsigned char>(ch)) * k_prime;
    }
    for (const auto ch : a_name)
    {
        first = (first ^ static_cast<unsigned char>(ch)) * k_prime;
        second = (second ^ static_cast<unsigned char>(ch)) * k_prime;
    }
    for (const auto ch : a_scope)
    {
        second = (second ^ static_cast<unsigned char>(ch)) * k_prime;
    }
    // 永続キー用の非暗号学的 Hash を UUIDv8 の表記に格納し、Model 内の重複も別途検査する
    std::array<std::uint8_t, 16> bytes{};
    for (std::size_t index = 0; index < 8; ++index)
    {
        bytes[index] = static_cast<std::uint8_t>(first >> (56 - index * 8));
        bytes[index + 8] = static_cast<std::uint8_t>(second >> (56 - index * 8));
    }
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0f) | 0x80);
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3f) | 0x80);
    constexpr std::string_view k_hex = "0123456789abcdef";
    std::string id;
    id.reserve(36);
    for (std::size_t index = 0; index < bytes.size(); ++index)
    {
        if (index == 4 || index == 6 || index == 8 || index == 10)
        {
            id.push_back('-');
        }
        id.push_back(k_hex[bytes[index] >> 4]);
        id.push_back(k_hex[bytes[index] & 0x0f]);
    }
    return id;
}

/// @brief 使用中の Assimp Material を永続 Slot と Diffuse の所有値に変換する
Result<SourceMaterial> read_material(IFileSystem &a_files, const Path &a_root, const Path &a_source, const ObjIo &a_io,
                                   const aiMaterial &a_material, bool a_isDefault, bool a_isFbx = false)
{
    aiString label;
    if (a_material.Get(AI_MATKEY_NAME, label) != AI_SUCCESS || label.length == 0 ||
        !is_valid_utf8_text({label.C_Str(), label.length}))
    {
        return Result<SourceMaterial>::failure({ErrorCategory::InvalidArgument, "ObjImporter.material_name"});
    }
    auto texture = resolve_texture(a_files, a_root, a_source, a_io, a_material, a_isFbx);
    if (!texture.has_value())
    {
        return Result<SourceMaterial>::failure(*texture.try_error());
    }
    aiColor3D diffuse(1.0f, 1.0f, 1.0f);
    ai_real alpha = 1.0f;
    a_material.Get(AI_MATKEY_COLOR_DIFFUSE, diffuse);
    a_material.Get(AI_MATKEY_OPACITY, alpha);
    std::array<float, 4> color = {diffuse.r, diffuse.g, diffuse.b, alpha};
    aiColor4D baseColor;
    if (a_isFbx && a_material.Get(AI_MATKEY_BASE_COLOR, baseColor) == AI_SUCCESS)
    {
        color = {baseColor.r, baseColor.g, baseColor.b, baseColor.a};
    }
    for (auto &channel : color)
    {
        if (!std::isfinite(channel))
        {
            return Result<SourceMaterial>::failure({ErrorCategory::InvalidArgument, "ObjImporter.material_color"});
        }
        channel = std::clamp(channel, 0.0f, 1.0f);
    }
    const std::string_view name(label.C_Str(), label.length);
    return Result<SourceMaterial>::success({a_isDefault ? "default" : "mtl:" + std::string(name),
                                          std::string(name), color, texture.take_value()});
}

/// @brief 静的 GLB の Node 階層から座標と法線の変換を求め、鏡映時は面の向きも保つ
struct NodeTransform final
{
    aiMatrix4x4 positions;
    aiMatrix3x3 normals;
    bool reversesWinding;
};

/// @brief 法線には拡大率を含む線形部分の逆転置を使う
Result<NodeTransform> make_node_transform(const aiMatrix4x4 &a_world)
{
    aiMatrix3x3 normals(a_world);
    const auto determinant = normals.Determinant();
    if (!std::isfinite(determinant) || determinant == 0 || a_world.d1 != 0 || a_world.d2 != 0 ||
        a_world.d3 != 0 || a_world.d4 != 1)
    {
        return Result<NodeTransform>::failure({ErrorCategory::InvalidArgument, "GlbImporter.node_transform"});
    }
    normals.Inverse().Transpose();
    return Result<NodeTransform>::success({a_world, normals, determinant < 0});
}

/// @brief 共通座標の頂点を一つ追加し、Mesh の位置・法線・UV の範囲を揃える
Result<void> append_vertex(const aiMesh &a_source, unsigned int a_vertex, bool a_hasUv, MeshDescriptor &a_mesh,
                           const NodeTransform *a_transform)
{
    auto position = a_source.mVertices[a_vertex];
    auto normal = a_source.mNormals[a_vertex];
    if (a_transform)
    {
        position = a_transform->positions * position;
        normal = a_transform->normals * normal;
        const auto length = std::hypot(static_cast<double>(normal.x), normal.y, normal.z);
        if (length == 0 || !std::isfinite(length))
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "GlbImporter.node_normal"});
        }
        normal = {static_cast<ai_real>(normal.x / length), static_cast<ai_real>(normal.y / length),
                  static_cast<ai_real>(normal.z / length)};
    }
    const auto uv = a_hasUv ? a_source.mTextureCoords[0][a_vertex] : aiVector3D{};
    a_mesh.positions.push_back({position.x, position.y, position.z});
    a_mesh.normals.push_back({normal.x, normal.y, normal.z});
    a_mesh.uv0.push_back({uv.x, uv.y});
    return Result<void>::success();
}

/// @brief Assimp の一つの Material 範囲を Model 基準の頂点・Index に変換する
Result<ModelSubMesh> append_geometry(const aiMesh &a_source, SourceMaterial &a_material, MeshDescriptor &a_mesh,
                                      std::vector<std::uint32_t> &a_indices, const NodeTransform *a_transform)
{
    using SubMeshResult = Result<ModelSubMesh>;
    const bool hasUv = a_source.HasTextureCoords(0);
    if (!a_source.HasPositions() || !a_source.HasNormals() || !a_source.HasFaces() ||
        (a_material.requires_uv() && !hasUv))
    {
        return SubMeshResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.vertex_streams"});
    }
    const auto base = static_cast<std::uint32_t>(a_mesh.positions.size());
    if (a_source.mNumVertices > k_maxVertices - base ||
        a_source.mNumFaces > (k_maxIndices - a_indices.size()) / 3)
    {
        return SubMeshResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.geometry_limit"});
    }
    a_material.hasUv = a_material.hasUv && hasUv;
    const auto firstIndex = static_cast<std::uint32_t>(a_indices.size());
    for (unsigned int vertex = 0; vertex < a_source.mNumVertices; ++vertex)
    {
        auto written = append_vertex(a_source, vertex, hasUv, a_mesh, a_transform);
        if (!written.has_value())
        {
            return SubMeshResult::failure(*written.try_error());
        }
    }
    for (unsigned int face = 0; face < a_source.mNumFaces; ++face)
    {
        const auto &triangle = a_source.mFaces[face];
        if (triangle.mNumIndices != 3 || !triangle.mIndices)
        {
            return SubMeshResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.triangles_required"});
        }
        for (unsigned int corner = 0; corner < 3; ++corner)
        {
            const auto sourceCorner = a_transform && a_transform->reversesWinding ? 2 - corner : corner;
            if (triangle.mIndices[sourceCorner] >= a_source.mNumVertices)
            {
                return SubMeshResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.index_range"});
            }
            a_indices.push_back(base + triangle.mIndices[sourceCorner]);
        }
    }
    // 半透明の手動 Override が解決されるまでは描画順を維持する
    return SubMeshResult::success({firstIndex, static_cast<std::uint32_t>(a_indices.size()) - firstIndex,
                                   a_material.id});
}

/// @brief Part 内の頂点数に合わせて Index の格納幅を選ぶ
Result<MeshData> build_mesh(MeshDescriptor a_descriptor, std::vector<std::uint32_t> a_indices)
{
    if (a_descriptor.positions.size() <= std::size_t{std::numeric_limits<std::uint16_t>::max()} + 1)
    {
        std::vector<std::uint16_t> compact(a_indices.size());
        std::ranges::transform(a_indices, compact.begin(),
                               [](std::uint32_t a_index) { return static_cast<std::uint16_t>(a_index); });
        a_descriptor.indices = std::move(compact);
    }
    else
    {
        a_descriptor.indices = std::move(a_indices);
    }
    return MeshData::create(std::move(a_descriptor));
}

/// @brief Node ごとに Material 範囲をまとめる。Skin がある場合は Skin 評価前の頂点を保持する
template <class ReadMaterial>
Result<SourceGeometry> read_geometry(const aiScene &a_scene, ReadMaterial a_readMaterial, bool a_applyNodeTransform,
                                    detail::GlbSkin *a_skin = nullptr)
{
    using GeometryResult = Result<SourceGeometry>;
    MeshDescriptor descriptor;
    std::vector<std::uint32_t> indices;
    std::vector<ModelMesh> meshes;
    std::vector<SourceMaterial> materials;
    std::map<unsigned int, std::size_t> materialIndices;
    std::set<std::string, std::less<>> slotIds;
    std::vector<bool> visited(a_scene.mNumMeshes, false);
    std::vector<std::pair<const aiNode *, aiMatrix4x4>> pending{{a_scene.mRootNode, {}}};
    while (!pending.empty())
    {
        const auto [nodePointer, parent] = pending.back();
        pending.pop_back();
        const auto &node = *nodePointer;
        const auto world = a_applyNodeTransform ? parent * node.mTransformation : parent;
        for (auto index = node.mNumChildren; index > 0; --index)
        {
            pending.emplace_back(node.mChildren[index - 1], world);
        }
        if (node.mNumMeshes == 0)
        {
            continue;
        }
        std::optional<NodeTransform> transform;
        if (a_applyNodeTransform)
        {
            auto computed = make_node_transform(world);
            if (!computed.has_value())
            {
                return GeometryResult::failure(*computed.try_error());
            }
            transform.emplace(computed.take_value());
        }
        ModelMesh mesh{node.mName.length != 0 ? node.mName.C_Str() : "Mesh",
                        static_cast<std::uint32_t>(descriptor.positions.size()), 0, {}};
        for (const auto meshIndex : std::span(node.mMeshes, node.mNumMeshes))
        {
            if (meshIndex >= visited.size() || (!a_applyNodeTransform && visited[meshIndex]) ||
                !a_scene.mMeshes[meshIndex])
            {
                return GeometryResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.mesh_index"});
            }
            visited[meshIndex] = true;
            const auto &source = *a_scene.mMeshes[meshIndex];
            const auto materialIndex = source.mMaterialIndex;
            if (materialIndex >= a_scene.mNumMaterials || !a_scene.mMaterials[materialIndex])
            {
                return GeometryResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.material_index"});
            }
            const auto [found, isNew] = materialIndices.try_emplace(materialIndex, materials.size());
            if (isNew)
            {
                auto material = a_readMaterial(materialIndex);
                if (!material.has_value())
                {
                    return GeometryResult::failure(*material.try_error());
                }
                if (!slotIds.emplace(material.try_value()->id).second)
                {
                    return GeometryResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.material_slot_collision"});
                }
                materials.push_back(material.take_value());
            }
            auto submesh = append_geometry(source, materials[found->second], descriptor, indices,
                                            transform ? &*transform : nullptr);
            if (!submesh.has_value())
            {
                return GeometryResult::failure(*submesh.try_error());
            }
            if (a_skin)
            {
                auto weights = detail::append_glb_skin_vertices(source, *a_skin);
                if (!weights.has_value())
                {
                    return GeometryResult::failure(*weights.try_error());
                }
            }
            mesh.submeshes.push_back(submesh.take_value());
        }
        mesh.vertexCount = static_cast<std::uint32_t>(descriptor.positions.size()) - mesh.firstVertex;
        meshes.push_back(std::move(mesh));
    }
    if (!a_applyNodeTransform && !std::ranges::all_of(visited, [](bool a_visited) { return a_visited; }))
    {
        return GeometryResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.unreferenced_mesh"});
    }
    if (a_skin)
    {
        descriptor.skin = std::move(a_skin->mesh);
    }
    auto geometry = build_mesh(std::move(descriptor), std::move(indices));
    return geometry.has_value()
        ? GeometryResult::success({geometry.take_value(), std::move(meshes), std::move(materials)})
        : GeometryResult::failure(*geometry.try_error());
}

/// @brief OBJ の右手系と面の順序を保ち、下原点の UV を PNG の上原点へ合わせる
Result<SourceGeometry> parse_obj(IFileSystem &a_files, const Path &a_root, const Path &a_source)
{
    using ObjResult = Result<SourceGeometry>;
    Assimp::Importer importer;
    auto io = std::make_unique<ObjIo>(a_files, a_root, a_source);
    const auto *sourceIo = io.get();
    importer.SetIOHandler(io.release());
    constexpr unsigned int flags = aiProcess_Triangulate | aiProcess_JoinIdenticalVertices | aiProcess_GenNormals |
                                   aiProcess_FlipUVs | aiProcess_ValidateDataStructure;
    const auto *scene = importer.ReadFile(a_source.utf8(), flags);
    if (sourceIo->error())
    {
        return ObjResult::failure(*sourceIo->error());
    }
    if (!scene || !scene->mRootNode || !scene->HasMeshes() || !scene->HasMaterials())
    {
        return ObjResult::failure({ErrorCategory::InvalidArgument, std::string("ObjImporter.read:") +
                                                                        importer.GetErrorString()});
    }
    return read_geometry(*scene, [&](unsigned int a_index)
    {
        return read_material(a_files, a_root, a_source, *sourceIo, *scene->mMaterials[a_index], a_index == 0);
    }, false);
}

/// @brief GLB の Material を共通の Import 計画へ渡し、画像は Assimp Scene の所有領域を借りる
Result<SourceMaterial> read_glb_material(const aiScene &a_scene, unsigned int a_index)
{
    auto material = detail::read_glb_material(a_scene, a_index);
    if (!material.has_value())
    {
        return Result<SourceMaterial>::failure(*material.try_error());
    }
    auto value = material.take_value();
    return Result<SourceMaterial>::success({std::move(value.key), std::move(value.name), value.color,
                                           std::nullopt, true, value.png, value.metallicRoughness,
                                           value.metallicRoughnessPng, value.alpha, value.surface});
}

/// @brief 静的 GLB だけ Node の配置を焼き込み、Skinned Mesh は骨格と元の頂点を Model に渡す
Result<SourceGeometry> read_glb_geometry(const aiScene &a_scene, const detail::GlbSkinSource &a_skinSource)
{
    const auto readMaterial = [&](unsigned int a_index) { return read_glb_material(a_scene, a_index); };
    if (a_skinSource.joints.empty())
    {
        return read_geometry(a_scene, readMaterial, true);
    }
    auto skin = detail::read_glb_skin(a_scene, a_skinSource);
    if (!skin.has_value())
    {
        return Result<SourceGeometry>::failure(*skin.try_error());
    }
    return read_geometry(a_scene, readMaterial, false, skin.try_value());
}

/// @brief Content 内だけから GLB を読み取り、埋め込み PNG は依存の公開が終わるまで Scene から借りる
Result<SourceGeometry> parse_glb(IFileSystem &a_files, const Path &a_root, const Path &a_source,
                              Assimp::Importer &a_importer)
{
    const auto info = inspect_source(a_files, a_root, a_source);
    if (!info.has_value())
    {
        return Result<SourceGeometry>::failure(*info.try_error());
    }
    if (info.try_value()->size > k_maxModelSourceBytes)
    {
        return Result<SourceGeometry>::failure({ErrorCategory::InvalidArgument, "ObjImporter.source_budget"});
    }
    const auto bytes = a_files.read_all(a_source, k_maxModelSourceBytes);
    if (!bytes.has_value())
    {
        return Result<SourceGeometry>::failure(*bytes.try_error());
    }
    detail::GlbSkinSource skin;
    const auto opened = detail::open_glb(a_importer, *bytes.try_value(), skin);
    if (!opened.has_value())
    {
        return Result<SourceGeometry>::failure(*opened.try_error());
    }
    return read_glb_geometry(**opened.try_value(), skin);
}

/// @brief FBX の軸と単位を宣言から読み、Scene 内の配置ごとメートル基準へ変換する
Result<aiMatrix4x4> fbx_basis(const aiScene &a_scene)
{
    using basisResult = Result<aiMatrix4x4>;
    std::array<std::int32_t, 3> axes{0, 1, 2};
    std::array<std::int32_t, 3> signs{1, 1, 1};
    float centimeters = 1.0f;
    if (const auto *metadata = a_scene.mMetaData)
    {
        metadata->Get("CoordAxis", axes[0]);
        metadata->Get("UpAxis", axes[1]);
        metadata->Get("FrontAxis", axes[2]);
        metadata->Get("CoordAxisSign", signs[0]);
        metadata->Get("UpAxisSign", signs[1]);
        metadata->Get("FrontAxisSign", signs[2]);
        metadata->Get("UnitScaleFactor", centimeters);
    }
    auto sortedAxes = axes;
    std::ranges::sort(sortedAxes);
    if (sortedAxes != std::array<std::int32_t, 3>{0, 1, 2} || !std::isfinite(centimeters) || centimeters <= 0 ||
        !std::ranges::all_of(signs, [](auto a_sign) { return a_sign == 1 || a_sign == -1; }))
    {
        return basisResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.fbx_axes_or_units"});
    }
    std::array<aiVector3D, 3> rows{};
    for (std::size_t row = 0; row < rows.size(); ++row)
    {
        rows[row][axes[row]] = signs[row] * centimeters * 0.01f;
    }
    return basisResult::success({rows[0].x, rows[0].y, rows[0].z, 0,
                                 rows[1].x, rows[1].y, rows[1].z, 0,
                                 rows[2].x, rows[2].y, rows[2].z, 0,
                                 0, 0, 0, 1});
}

struct SceneMeshRef final
{
    const aiMesh *mesh;
    std::string_view name;
    NodeTransform transform;
    std::optional<std::size_t> nodeIndex;
};

struct SceneNodeSource final
{
    std::string_view name;
    std::string_view sourceName;
    std::optional<std::size_t> parentIndex;
    aiMatrix4x4 local;
    bool hasGeometry;
};

struct SceneMeshSource final
{
    std::vector<SceneMeshRef> meshes;
    std::vector<ImportedSceneNode> nodes;
};

/// @brief Scene と Prefab が保持する既存 Part の Mesh 番号を元 Node の ID に対応付ける
struct SceneNodePage final
{
    std::string assetId;
    std::vector<std::string> nodes;
};

using sceneNodeLayout = std::vector<SceneNodePage>;

/// @brief FBX 名を保持し、Scene の名前として扱えない場合だけ代替名を使う
std::string_view scene_node_name(const aiNode &a_node)
{
    const std::string_view name(a_node.mName.C_Str(), a_node.mName.length);
    if (name.empty() || !is_valid_utf8_text(name) || std::ranges::any_of(name, [](unsigned char a_char)
        { return a_char < 0x20 || a_char == 0x7f; }))
    {
        return "Mesh";
    }
    return name;
}

/// @brief Mesh の祖先を残し、元の順番で親を先に登録して局所姿勢を Scene 型へ変換する
Result<void> retain_scene_nodes(std::vector<SceneNodeSource> &a_sources, SceneMeshSource &a_output)
{
    for (auto itr = a_sources.rbegin(); itr != a_sources.rend(); ++itr)
    {
        if (itr->hasGeometry && itr->parentIndex)
        {
            a_sources[*itr->parentIndex].hasGeometry = true;
        }
    }
    std::vector<std::size_t> remap(a_sources.size());
    std::set<std::string, std::less<>> nodeIds;
    for (std::size_t index = 0; index < a_sources.size(); ++index)
    {
        const auto &source = a_sources[index];
        if (!source.hasGeometry)
        {
            continue;
        }
        // Assimp の列 Vector 行列を CueEngine の行 Vector 行列に転置する
        math::float4x4 matrix;
        for (std::size_t row = 0; row < 4; ++row)
        {
            for (std::size_t column = 0; column < 4; ++column)
            {
                matrix.values[row][column] = source.local[static_cast<unsigned int>(column)][row];
            }
        }
        auto local = math::decompose_transform(matrix);
        if (!local.has_value())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                "SceneImporter.node_local_transform:" + std::string(source.name) + ':' + local.try_error()->operation});
        }
        const auto parent = source.parentIndex ? std::optional{remap[*source.parentIndex]} : std::nullopt;
        // Assimp は FBX の数値 ID を公開しないため、表示名の補正前に元の階層から ID を求める
        const std::string_view scope = parent ? a_output.nodes[*parent].sourceId : "CueEngine.FbxNode";
        auto sourceId = stable_id(scope, source.sourceName);
        if (!nodeIds.emplace(sourceId).second)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                "SceneImporter.ambiguous_node:" + std::string(source.name)});
        }
        auto name = source.name;
        while (!name.empty() && name.front() == ' ')
        {
            name.remove_prefix(1);
        }
        while (!name.empty() && name.back() == ' ')
        {
            name.remove_suffix(1);
        }
        remap[index] = a_output.nodes.size();
        a_output.nodes.push_back({std::string(name.empty() || name.size() > 256 ? "Node" : name),
                                 parent, local.take_value(), {}, std::move(sourceId)});
    }
    for (auto &mesh : a_output.meshes)
    {
        mesh.nodeIndex = remap[*mesh.nodeIndex];
    }
    return Result<void>::success();
}

/// @brief 全 Mesh の配置と変換時の上限を検証してから、頂点や Index の複製を始める
Result<SceneMeshSource> collect_scene_meshes(const aiScene &a_scene, const aiMatrix4x4 &a_basis,
                                            std::size_t a_decodedBudget, bool a_preserveNodes)
{
    using sceneResult = Result<SceneMeshSource>;
    struct PendingNode final
    {
        const aiNode *node;
        aiMatrix4x4 parent;
        std::optional<std::size_t> parentIndex;
    };
    SceneMeshSource output;
    std::vector<SceneNodeSource> sources;
    std::vector<PendingNode> pending{{a_scene.mRootNode, a_basis, std::nullopt}};
    std::size_t nodeCount = 0;
    std::size_t bytesRemaining = a_decodedBudget;
    while (!pending.empty())
    {
        const auto [node, parent, parentIndex] = pending.back();
        pending.pop_back();
        if (!node || ++nodeCount > k_maxSceneNodes || node->mNumChildren > k_maxSceneNodes - nodeCount - pending.size() ||
            node->mNumMeshes > k_maxSceneNodes - output.meshes.size())
        {
            return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.node_budget"});
        }
        const auto world = parent * node->mTransformation;
        const auto name = scene_node_name(*node);
        std::optional<std::size_t> nodeIndex;
        // Assimp が作る空の RootNode は省き、その軸と単位は元 FBX の最上位 Node に適用する
        if (a_preserveNodes && (node != a_scene.mRootNode || node->mNumMeshes != 0))
        {
            nodeIndex = sources.size();
            sources.push_back({name, {node->mName.C_Str(), node->mName.length}, parentIndex,
                               parentIndex ? node->mTransformation : world, node->mNumMeshes != 0});
        }
        for (auto index = node->mNumChildren; index > 0; --index)
        {
            pending.push_back({node->mChildren[index - 1], world, nodeIndex});
        }
        if (node->mNumMeshes == 0)
        {
            continue;
        }
        auto transform = make_node_transform(world);
        if (!transform.has_value())
        {
            return sceneResult::failure(*transform.try_error());
        }
        for (const auto meshIndex : std::span(node->mMeshes, node->mNumMeshes))
        {
            const auto *mesh = meshIndex < a_scene.mNumMeshes ? a_scene.mMeshes[meshIndex] : nullptr;
            if (!mesh || !mesh->HasPositions() || !mesh->HasNormals() || !mesh->HasFaces() ||
                mesh->HasBones() || mesh->mNumAnimMeshes != 0 || mesh->mMaterialIndex >= a_scene.mNumMaterials ||
                !a_scene.mMaterials[mesh->mMaterialIndex])
            {
                return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.static_mesh_required"});
            }
            // Assimp の頂点、分割後の頂点複製、Index、保存用 Geometry を見積もる
            constexpr std::uint64_t k_vertexBytes = 80;
            constexpr std::uint64_t k_faceBytes = 256;
            const auto required = mesh->mNumVertices * k_vertexBytes + mesh->mNumFaces * k_faceBytes;
            if (required > bytesRemaining)
            {
                return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.decoded_budget"});
            }
            bytesRemaining -= static_cast<std::size_t>(required);
            output.meshes.push_back({mesh, name, *transform.try_value(), nodeIndex});
        }
    }
    if (output.meshes.empty())
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.empty_scene"});
    }
    if (a_preserveNodes)
    {
        auto retained = retain_scene_nodes(sources, output);
        if (!retained.has_value())
        {
            return sceneResult::failure(*retained.try_error());
        }
    }
    return sceneResult::success(std::move(output));
}

/// @brief 既存 Node の順に戻し、新規 Node は末尾へ配置して保存済み Mesh 番号を保つ
Result<void> order_scene_meshes(SceneMeshSource &a_source, const sceneNodeLayout &a_previous)
{
    std::map<std::string_view, std::size_t, std::less<>> order;
    for (const auto &page : a_previous)
    {
        for (const auto &node : page.nodes)
        {
            order.try_emplace(node, order.size());
        }
    }
    std::set<std::string_view, std::less<>> present;
    for (const auto &mesh : a_source.meshes)
    {
        present.emplace(a_source.nodes[*mesh.nodeIndex].sourceId);
    }
    for (const auto &page : a_previous)
    {
        const auto missing = std::ranges::find_if(page.nodes, [&](const auto &a_id)
        {
            return !present.contains(a_id);
        });
        if (missing != page.nodes.end())
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument,
                                          "SceneImporter.source_node_missing:" + *missing});
        }
    }
    const auto rank = [&](const SceneMeshRef &a_mesh)
    {
        const auto found = order.find(a_source.nodes[*a_mesh.nodeIndex].sourceId);
        return found == order.end() ? order.size() : found->second;
    };
    std::ranges::stable_sort(a_source.meshes, {}, rank);
    return Result<void>::success();
}

struct ScenePartGeometry final
{
    MeshDescriptor descriptor;
    std::vector<std::uint32_t> indices;
    std::vector<ModelMesh> meshes;
    std::vector<std::size_t> nodeIndices;
    std::set<std::string, std::less<>> materialKeys;
};

struct SceneGeometry final
{
    std::vector<ScenePartGeometry> parts;
    std::map<std::string, SourceMaterial, std::less<>> materials;
};

/// @brief 一つの Instance を三角形境界で分け、各 Part で局所 Index を張り直す
Result<void> partition_mesh(const SceneMeshRef &a_source, const SourceMaterial &a_material,
                            const ModelSceneImportBudget &a_budget, std::vector<ScenePartGeometry> &a_parts,
                            const sceneNodeLayout &a_previous, std::span<const ImportedSceneNode> a_nodes)
{
    const auto &source = *a_source.mesh;
    const bool hasUv = source.HasTextureCoords(0);
    if (!hasUv && a_material.requires_uv())
    {
        return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneImporter.texture_requires_uv:" +
                                                                     a_material.name});
    }
    constexpr auto k_unmapped = std::numeric_limits<std::uint32_t>::max();
    std::vector<std::uint32_t> remap(source.mNumVertices, k_unmapped);
    std::vector<unsigned int> mapped;
    auto *part = &a_parts.back();
    const auto extendsNode = [&]()
    {
        return a_source.nodeIndex && !part->nodeIndices.empty() && part->nodeIndices.back() == *a_source.nodeIndex;
    };
    const auto atPreviousBoundary = [&]()
    {
        const auto pageIndex = a_parts.size() - 1;
        return a_source.nodeIndex && !extendsNode() && pageIndex + 1 < a_previous.size() &&
            part->nodeIndices.size() == a_previous[pageIndex].nodes.size() &&
            a_previous[pageIndex + 1].nodes.front() == a_nodes[*a_source.nodeIndex].sourceId;
    };
    bool hasRange = false;
    for (const auto &face : std::span(source.mFaces, source.mNumFaces))
    {
        if (face.mNumIndices != 3 || !face.mIndices)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneImporter.triangles_required"});
        }
        std::size_t needed = 0;
        std::array<unsigned int, 3> corners{};
        for (std::size_t i = 0; i < corners.size(); ++i)
        {
            corners[i] = face.mIndices[a_source.transform.reversesWinding ? 2 - i : i];
            if (corners[i] >= remap.size())
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneImporter.index_range"});
            }
            const auto previousCorners = std::span(corners).first(i);
            if (remap[corners[i]] == k_unmapped &&
                std::ranges::find(previousCorners, corners[i]) == previousCorners.end())
            {
                ++needed;
            }
        }
        if ((!hasRange && atPreviousBoundary()) ||
            part->descriptor.positions.size() + needed > a_budget.maxPartVertices ||
            part->indices.size() + corners.size() > a_budget.maxPartIndices ||
            (!hasRange && ((!extendsNode() && part->meshes.size() >= k_maxPartMeshes) ||
                (part->materialKeys.size() >= k_maxModelMaterialSlots && !part->materialKeys.contains(a_material.id)))))
        {
            if (a_parts.size() >= a_budget.maxParts)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "SceneImporter.part_budget"});
            }
            a_parts.emplace_back();
            part = &a_parts.back();
            for (const auto index : mapped)
            {
                remap[index] = k_unmapped;
            }
            mapped.clear();
            hasRange = false;
        }
        if (!hasRange)
        {
            part->materialKeys.emplace(a_material.id);
            ModelSubMesh subMesh{static_cast<std::uint32_t>(part->indices.size()), 0, a_material.id};
            // Assimp が材質ごとに分けた Mesh は同じ Node の複数の SubMesh として保持する
            if (extendsNode())
            {
                part->meshes.back().submeshes.push_back(std::move(subMesh));
            }
            else
            {
                part->meshes.push_back({std::string(a_source.name),
                    static_cast<std::uint32_t>(part->descriptor.positions.size()), 0, {std::move(subMesh)}});
                if (a_source.nodeIndex)
                {
                    part->nodeIndices.push_back(*a_source.nodeIndex);
                }
            }
            hasRange = true;
        }
        auto &range = part->meshes.back();
        for (const auto vertex : corners)
        {
            if (remap[vertex] == k_unmapped)
            {
                remap[vertex] = static_cast<std::uint32_t>(part->descriptor.positions.size());
                // 保持した Node の姿勢は描画時に適用する。Index の面の向きは初期姿勢に合わせる
                auto appended = append_vertex(source, vertex, hasUv, part->descriptor,
                                              a_source.nodeIndex ? nullptr : &a_source.transform);
                if (!appended.has_value())
                {
                    return appended;
                }
                mapped.push_back(vertex);
                ++range.vertexCount;
            }
            part->indices.push_back(remap[vertex]);
        }
        range.submeshes.back().indexCount += static_cast<std::uint32_t>(corners.size());
    }
    return Result<void>::success();
}

/// @brief Material を一度だけ検証し、複数 Part の割当てを同じ元キーに揃える
template <class ReadMaterial>
Result<SceneGeometry> split_scene(const SceneMeshSource &a_source, ReadMaterial a_readMaterial,
                                  const ModelSceneImportBudget &a_budget, const sceneNodeLayout &a_previous)
{
    using splitResult = Result<SceneGeometry>;
    SceneGeometry output;
    std::map<unsigned int, SourceMaterial *> materials;
    output.parts.emplace_back();
    for (const auto &mesh : a_source.meshes)
    {
        const auto materialIndex = mesh.mesh->mMaterialIndex;
        const auto [record, isNew] = materials.try_emplace(materialIndex, nullptr);
        if (isNew)
        {
            if (materials.size() > k_maxSceneMaterials)
            {
                return splitResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.material_budget"});
            }
            auto value = a_readMaterial(materialIndex);
            if (!value.has_value())
            {
                return splitResult::failure(*value.try_error());
            }
            auto material = value.take_value();
            if (output.materials.contains(material.id))
            {
                material.id += ":index:" + std::to_string(materialIndex);
            }
            auto key = material.id;
            const auto [found, unique] = output.materials.try_emplace(std::move(key), std::move(material));
            if (!unique)
            {
                return splitResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.material_slot_collision"});
            }
            record->second = &found->second;
        }
        record->second->hasUv = record->second->hasUv && mesh.mesh->HasTextureCoords(0);
        auto written = partition_mesh(mesh, *record->second, a_budget, output.parts, a_previous, a_source.nodes);
        if (!written.has_value())
        {
            return splitResult::failure(*written.try_error());
        }
    }
    return splitResult::success(std::move(output));
}

/// @brief 検証済みの OBJ 内キーを Model 固有の永続 Slot ID へ変換する
Result<void> assign_slot_ids(SourceGeometry &a_source, std::string_view a_modelId, bool a_isGlb)
{
    std::map<std::string, std::string, std::less<>> remapped;
    std::set<std::string, std::less<>> assigned;
    for (auto &material : a_source.materials)
    {
        auto id = material.id == "default" ? material.id :
                  stable_id(a_modelId, a_isGlb ? material.id : material.name);
        if (!assigned.emplace(id).second)
        {
            return Result<void>::failure({ErrorCategory::InvalidArgument, "ObjImporter.material_slot_collision"});
        }
        auto key = std::exchange(material.id, std::move(id));
        remapped.emplace(std::move(key), material.id);
    }
    for (auto &mesh : a_source.meshes)
    {
        for (auto &submesh : mesh.submeshes)
        {
            submesh.materialSlotId = remapped.at(submesh.materialSlotId);
        }
    }
    return Result<void>::success();
}

/// @brief 新規 ID が既存 Asset と同じ Import で予約済みの Asset に重複しないことを確認する
Result<std::string> reserve_id(const AssetCatalog &a_catalog, const std::function<Result<std::string>()> &a_generator,
                               std::span<const std::string> a_reserved = {})
{
    auto id = a_generator();
    if (!id.has_value())
    {
        return id;
    }
    const auto &value = *id.try_value();
    const auto matches = [&](const auto &a_asset) { return a_asset.assetId == value; };
    if (!is_valid_asset_id(value) || std::ranges::find(a_reserved, value) != a_reserved.end() ||
        std::ranges::any_of(a_catalog.models(), matches) || std::ranges::any_of(a_catalog.materials(), matches) ||
        std::ranges::any_of(a_catalog.textures(), matches) || std::ranges::any_of(a_catalog.tables(), matches) ||
        std::ranges::any_of(a_catalog.audio_clips(), matches))
    {
        return Result<std::string>::failure({ErrorCategory::InvalidArgument, "ObjImporter.asset_id"});
    }
    return id;
}

/// @brief Import で新規登録する Texture と、作成した場合に限り回収する Metadata
struct TextureWrite final
{
    Path source;
    Path sidecar;
    std::string assetId;
    std::span<const std::byte> newImage;
    TextureColorSpace colorSpace;
};

/// @brief 新規または既存 Material の更新内容と、失敗時に戻す旧世代
struct MaterialWrite final
{
    Path path;
    std::string text;
    std::optional<std::vector<std::byte>> original;
};

/// @brief 全スロットを検証し終えてから、依存順に公開するための書込み計画
struct ImportPlan final
{
    std::vector<std::string> reservedIds;
    std::vector<TextureWrite> textures;
    std::vector<MaterialWrite> materials;
    std::set<std::string, std::less<>> translucentSlots;
};

/// @brief 透過面を除き、Material と描画区画をまたがない範囲で Cache と Overdraw を最適化する
Result<void> optimize_model_sections(MeshData &a_mesh, const ModelAsset &a_model, const ImportPlan &a_plan)
{
    for (const auto &mesh : a_model.meshes)
    {
        for (const auto &section : mesh.submeshes)
        {
            const auto order = a_plan.translucentSlots.contains(section.materialSlotId)
                ? MeshTriangleOrder::Preserve : MeshTriangleOrder::VertexCacheAndOverdraw;
            auto ordered = a_mesh.optimize_triangle_order(section.firstIndex, section.indexCount, order);
            if (!ordered.has_value())
            {
                return ordered;
            }
        }
    }
    return Result<void>::success();
}

/// @brief 同じ画像を色空間ごとに共有し、差替え時も既存の参照先が変わらない名前を作る
Result<Path> embedded_texture_path(const Path &a_source, std::span<const std::byte> a_png,
                                   TextureColorSpace a_colorSpace)
{
    std::uint64_t fingerprint = 14695981039346656037ull;
    for (const auto byte : a_png)
    {
        fingerprint = (fingerprint ^ std::to_integer<unsigned int>(byte)) * 1099511628211ull;
    }
    std::array<char, 16> hex{};
    const auto converted = std::to_chars(hex.data(), hex.data() + hex.size(), fingerprint, 16);
    const auto prefix = a_colorSpace == TextureColorSpace::Linear ? ".glb-linear-" : ".glb-";
    return a_source.parent().join(a_source.stem() + prefix + std::string(hex.data(), converted.ptr) + ".png");
}

/// @brief 使われている Slot ID を引き直し、単一 Material だった V1 の割当てを持ち越す
Result<void> preserve_default_slot(SourceGeometry &a_source, const ModelAsset *a_previous)
{
    if (!a_previous)
    {
        return Result<void>::success();
    }
    auto slot = a_source.materials.end();
    if (a_previous->meshes.empty() && a_source.materials.size() == 1)
    {
        slot = a_source.materials.begin();
    }
    else
    {
        const auto &previousSlots = a_previous->materialSlots;
        const auto oldDefault = std::ranges::find(previousSlots, "default", &ModelMaterialSlot::id);
        const bool usedDefault = std::ranges::any_of(a_previous->meshes, [](const ModelMesh &a_mesh)
        {
            return std::ranges::find(a_mesh.submeshes, "default", &ModelSubMesh::materialSlotId) != a_mesh.submeshes.end();
        });
        if (oldDefault != previousSlots.end() && usedDefault)
        {
            slot = std::ranges::find(a_source.materials, oldDefault->name, &SourceMaterial::name);
            const auto implicit = std::ranges::find(a_source.materials, "default", &SourceMaterial::id);
            if (implicit != a_source.materials.end() && slot != implicit)
            {
                return Result<void>::failure({ErrorCategory::InvalidArgument, "ObjImporter.ambiguous_default_slot"});
            }
        }
    }
    if (slot != a_source.materials.end() && slot->id != "default")
    {
        const auto oldId = std::exchange(slot->id, "default");
        for (auto &mesh : a_source.meshes)
        {
            for (auto &submesh : mesh.submeshes)
            {
                if (submesh.materialSlotId == oldId)
                {
                    submesh.materialSlotId = "default";
                }
            }
        }
    }
    return Result<void>::success();
}

/// @brief 同じ Texture を使う各 Material に同じ ID を渡し、未登録の Metadata を一度だけ予約する
Result<std::optional<std::string>> plan_texture(IFileSystem &a_files, const AssetCatalog &a_catalog,
                                                const Path &a_source, std::optional<Path> a_texture,
                                                std::span<const std::byte> a_embedded, TextureColorSpace a_colorSpace,
                                                const std::function<Result<std::string>()> &a_generateId,
                                                ImportPlan &a_plan)
{
    using TextureIdResult = Result<std::optional<std::string>>;
    const auto embedded = a_embedded;
    std::span<const std::byte> newImage;
    if (!embedded.empty())
    {
        auto destination = embedded_texture_path(a_source, embedded, a_colorSpace);
        if (!destination.has_value())
        {
            return TextureIdResult::failure(*destination.try_error());
        }
        a_texture = destination.take_value();
        auto info = a_files.stat(*a_texture);
        if (!info.has_value())
        {
            return TextureIdResult::failure(*info.try_error());
        }
        if (const auto &file = *info.try_value())
        {
            // 同名 File が別内容なら、既存の Asset と同一視せず Import を中止する
            if (file->type != FileType::Regular || file->size != embedded.size())
            {
                return TextureIdResult::failure({ErrorCategory::InvalidArgument,
                                                 "GlbImporter.image_conflict:" + a_texture->utf8()});
            }
            const auto bytes = a_files.read_all(*a_texture, embedded.size());
            if (!bytes.has_value())
            {
                return TextureIdResult::failure(*bytes.try_error());
            }
            if (!std::ranges::equal(*bytes.try_value(), embedded))
            {
                return TextureIdResult::failure({ErrorCategory::InvalidArgument,
                                                 "GlbImporter.image_conflict:" + a_texture->utf8()});
            }
        }
        else
        {
            newImage = embedded;
        }
    }
    if (!a_texture)
    {
        return TextureIdResult::success(std::nullopt);
    }
    const auto textures = a_catalog.textures();
    const auto existing = std::ranges::find_if(textures, [&](const TextureAsset &a_asset)
    { return a_asset.source.utf8() == a_texture->utf8(); });
    if (existing != textures.end())
    {
        if (existing->colorSpace != a_colorSpace)
        {
            const auto operation = a_colorSpace == TextureColorSpace::Srgb ? "ObjImporter.baseColorTexture.requires_srgb: "
                : "GlbImporter.metallicRoughnessTexture.requires_linear: ";
            return TextureIdResult::failure({ErrorCategory::InvalidArgument, operation + existing->source.utf8()});
        }
        return TextureIdResult::success(existing->assetId);
    }
    const auto planned = std::ranges::find_if(a_plan.textures, [&](const TextureWrite &a_write)
    { return a_write.source.utf8() == a_texture->utf8(); });
    if (planned != a_plan.textures.end())
    {
        if (planned->colorSpace != a_colorSpace || !std::ranges::equal(planned->newImage, newImage))
        {
            return TextureIdResult::failure({ErrorCategory::InvalidArgument,
                                             "GlbImporter.image_conflict:" + a_texture->utf8()});
        }
        return TextureIdResult::success(planned->assetId);
    }
    if (has_extension(*a_texture, ".dds"))
    {
        // 壊れた DDS への参照を公開しないよう、Metadata 発行前に Mip の範囲まで検証する
        const auto bytes = a_files.read_all(*a_texture, k_maxDdsSize);
        if (!bytes.has_value())
        {
            return TextureIdResult::failure(*bytes.try_error());
        }
        const auto decoded = decode_source_texture_dds(*bytes.try_value(), a_colorSpace);
        if (!decoded.has_value())
        {
            auto error = *decoded.try_error();
            error.operation += ": " + a_texture->utf8();
            return TextureIdResult::failure(std::move(error));
        }
    }
    auto id = reserve_id(a_catalog, a_generateId, a_plan.reservedIds);
    if (!id.has_value())
    {
        return TextureIdResult::failure(*id.try_error());
    }
    auto meta = a_texture->parent().join(a_texture->filename() + ".cuemeta");
    if (!meta.has_value())
    {
        return TextureIdResult::failure(*meta.try_error());
    }
    a_plan.reservedIds.push_back(*id.try_value());
    a_plan.textures.push_back({std::move(*a_texture), meta.take_value(), *id.try_value(), newImage, a_colorSpace});
    return TextureIdResult::success(id.take_value());
}

/// @brief 設定済み Slot をそのまま使うか、依存を検証して元 Material からの公開内容を準備する
Result<ModelMaterialSlot> plan_material(
    IFileSystem &a_files, const AssetCatalog &a_catalog, const Path &a_obj, std::string_view a_modelStem,
    const SourceMaterial &a_source,
    const ModelMaterialSlot *a_existing, const std::optional<std::string> &a_legacy,
    bool a_isSingle, ObjMaterialImport a_import, const std::function<Result<std::string>()> &a_generateId,
    ImportPlan &a_plan)
{
    using SlotResult = Result<ModelMaterialSlot>;
    if (a_existing && a_existing->name != a_source.name)
    {
        return SlotResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.material_slot_collision"});
    }
    ModelMaterialSlot slot{a_source.id, a_source.name, a_existing ? a_existing->materialAssetId : a_legacy};
    const MaterialAsset *registered = nullptr;
    if (slot.materialAssetId)
    {
        auto found = a_catalog.material(*slot.materialAssetId);
        if (!found.has_value())
        {
            return SlotResult::failure(*found.try_error());
        }
        registered = *found.try_value();
    }
    const bool retainExisting = (a_existing || a_legacy) && a_import == ObjMaterialImport::KeepExisting;
    // 既存材質をそのまま再利用する場合も手動設定を優先し、半透明の面順を保つ
    const auto alpha = a_source.alpha.value_or(registered ? registered->alpha : MaterialAlpha{});
    const auto alphaOverride = registered ? registered->alphaOverride : std::optional<MaterialAlpha>{};
    if (alphaOverride.value_or(alpha).mode == MaterialAlphaMode::Translucent)
    {
        a_plan.translucentSlots.emplace(slot.id);
    }
    // 元ファイルに定義されない Editor の追加表面設定は再取込で失わない
    auto surface = registered ? registered->surface : MaterialSurface{};
    if (!retainExisting && a_source.surface)
    {
        // GLB の元 Material を明示的に取り込む時だけ対応する画像と係数を更新する
        const auto &source = *a_source.surface;
        const auto normal = plan_texture(a_files, a_catalog, a_obj, std::nullopt, source.normal,
                                         TextureColorSpace::Linear, a_generateId, a_plan);
        const auto emissive = plan_texture(a_files, a_catalog, a_obj, std::nullopt, source.emissive,
                                           TextureColorSpace::Srgb, a_generateId, a_plan);
        const auto occlusion = plan_texture(a_files, a_catalog, a_obj, std::nullopt, source.occlusion,
                                            TextureColorSpace::Linear, a_generateId, a_plan);
        if (!normal.has_value() || !emissive.has_value() || !occlusion.has_value())
        {
            return SlotResult::failure(!normal.has_value() ? *normal.try_error()
                : !emissive.has_value() ? *emissive.try_error() : *occlusion.try_error());
        }
        surface.normalTexture = *normal.try_value();
        surface.emissiveTexture = *emissive.try_value();
        surface.occlusionTexture = *occlusion.try_value();
        surface.layers.emissive = source.layers.emissive;
        surface.layers.normalScale = source.layers.normalScale;
        surface.layers.occlusionStrength = source.layers.occlusionStrength;
        surface.layers.clearCoat = source.layers.clearCoat;
        surface.layers.coatRoughness = source.layers.coatRoughness;
    }
    if (!a_source.hasUv && (surface.normalTexture || surface.emissiveTexture || surface.occlusionTexture ||
                            surface.anisotropyTexture || surface.coatNormalTexture))
    {
        return SlotResult::failure({ErrorCategory::InvalidArgument,
            "ObjImporter.retained_material_requires_uv: " + a_obj.utf8() + " / " + a_source.name});
    }
    if (retainExisting)
    {
        if (registered && (registered->baseColorTexture || registered->metallicRoughnessTexture) && !a_source.hasUv)
        {
            return SlotResult::failure({ErrorCategory::InvalidArgument,
                "ObjImporter.retained_material_requires_uv: " + a_obj.utf8() + " / " + a_source.name});
        }
        // GLB の出典 Alpha は再 Import ごとに更新し、手動 Override と他の編集値を保持する
        if (!registered || !a_source.alpha || registered->alpha == *a_source.alpha)
        {
            return SlotResult::success(std::move(slot));
        }
    }

    // Slot 名は表示用にそのまま保存し、Windows の File 名には使わない
    auto path = registered ? Result<Path>::success(registered->source)
        : a_obj.parent().join(std::string(a_modelStem) + (a_isSingle ? "" : "-" + a_source.id) + ".cuemat");
    if (!path.has_value())
    {
        return SlotResult::failure(*path.try_error());
    }
    if (!registered)
    {
        auto exists = a_files.exists(*path.try_value());
        if (!exists.has_value())
        {
            return SlotResult::failure(*exists.try_error());
        }
        if (*exists.try_value())
        {
            return SlotResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.material_destination_exists"});
        }
        auto id = reserve_id(a_catalog, a_generateId, a_plan.reservedIds);
        if (!id.has_value())
        {
            return SlotResult::failure(*id.try_error());
        }
        slot.materialAssetId = id.take_value();
        a_plan.reservedIds.push_back(*slot.materialAssetId);
    }
    auto texture = retainExisting
        ? Result<std::optional<std::string>>::success(registered->baseColorTexture)
        : plan_texture(a_files, a_catalog, a_obj, a_source.externalTexture, a_source.embeddedPng,
                       TextureColorSpace::Srgb, a_generateId, a_plan);
    if (!texture.has_value())
    {
        return SlotResult::failure(*texture.try_error());
    }
    // MTL に存在しない係数は Editor で編集した値を残し、GLB は元 File の値を反映する
    const auto properties = retainExisting ? registered->metallicRoughness
        : a_source.metallicRoughness || !registered ? a_source.metallicRoughness : registered->metallicRoughness;
    auto map = !retainExisting && (a_source.metallicRoughness || !registered)
        ? plan_texture(a_files, a_catalog, a_obj, std::nullopt, a_source.metallicRoughnessPng,
                       TextureColorSpace::Linear, a_generateId, a_plan)
        : Result<std::optional<std::string>>::success(registered->metallicRoughnessTexture);
    if (!map.has_value())
    {
        return SlotResult::failure(*map.try_error());
    }
    if (*map.try_value() && !a_source.hasUv)
    {
        return SlotResult::failure({ErrorCategory::InvalidArgument,
            "ObjImporter.retained_material_requires_uv: " + a_obj.utf8() + " / " + a_source.name});
    }
    const auto color = retainExisting ? registered->baseColor : a_source.baseColor;
    auto text = serialize_material_asset({*slot.materialAssetId, *path.try_value(), color, texture.take_value(),
                                          properties, map.take_value(), alpha, alphaOverride, surface});
    const auto planned = std::ranges::find_if(a_plan.materials, [&](const MaterialWrite &a_write)
    { return a_write.path.utf8() == path.try_value()->utf8(); });
    if (planned != a_plan.materials.end())
    {
        return planned->text == text ? SlotResult::success(std::move(slot))
            : SlotResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.shared_material_conflict"});
    }
    std::optional<std::vector<std::byte>> original;
    if (registered)
    {
        auto bytes = a_files.read_all(registered->source, k_maxMaterialBytes);
        if (!bytes.has_value())
        {
            return SlotResult::failure(*bytes.try_error());
        }
        original.emplace(bytes.take_value());
    }
    a_plan.materials.push_back({path.take_value(), std::move(text), std::move(original)});
    return SlotResult::success(std::move(slot));
}

/// @brief 新規 File の内容を書き切り、他の Import が作った同名 File を上書きせず公開する
Result<void> publish_new_file(IFileSystem &a_files, const Path &a_path, std::span<const std::byte> a_data,
                               std::string_view a_modelId)
{
    auto staged = a_path.parent().join(a_path.filename() + '.' + std::string(a_modelId) + ".import");
    if (!staged.has_value())
    {
        return Result<void>::failure(*staged.try_error());
    }
    const auto &temp = *staged.try_value();
    Error allocationError{ErrorCategory::PlatformFailure, "ObjImporter.publish_allocation"};
    auto opened = a_files.open(temp, {FileAccess::Write, FileCreation::CreateNew, false, false, false});
    if (!opened.has_value())
    {
        return Result<void>::failure(*opened.try_error());
    }
    auto file = opened.take_value();
    const auto fail = [&](Error a_error)
    {
        file.reset();
        const auto removed = a_files.remove(temp);
        if (!removed.has_value())
        {
            a_error.operation += " / " + removed.try_error()->operation;
        }
        return Result<void>::failure(std::move(a_error));
    };
    try
    {
        while (!a_data.empty())
        {
            const auto written = file->write(a_data);
            if (!written.has_value())
            {
                return fail(*written.try_error());
            }
            const auto size = *written.try_value();
            if (size == 0 || size > a_data.size())
            {
                return fail({ErrorCategory::PlatformFailure, "ObjImporter.incomplete_write"});
            }
            a_data = a_data.subspan(size);
        }
        const auto flushed = file->flush();
        if (!flushed.has_value())
        {
            return fail(*flushed.try_error());
        }
        const auto closed = file->close();
        if (!closed.has_value())
        {
            return fail(*closed.try_error());
        }
        auto published = a_files.rename(temp, a_path);
        return published.has_value() ? std::move(published) : fail(std::move(*published.try_error()));
    }
    catch (const std::bad_alloc &)
    {
        return fail(std::move(allocationError));
    }
}

/// @brief 既存 Model の一括置換と新規公開を同じエラー型で扱う
Result<void> publish_model_file(IFileSystem &a_files, const ModelAsset &a_model, std::span<const std::byte> a_bytes,
                                bool a_exists)
{
    if (a_exists)
    {
        const auto saved = a_files.replace_file(a_model.source, a_bytes);
        return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
    }
    return publish_new_file(a_files, a_model.source, a_bytes, a_model.assetId);
}

/// @brief 変更した依存だけを逆順に戻し、復元できない Material の参照先を失効させない
void rollback_import(IFileSystem &a_files, std::span<const MaterialWrite> a_materials,
                     std::span<const TextureWrite> a_textures, Error &a_error)
{
    bool hasRemainingMaterials = false;
    for (auto it = a_materials.rbegin(); it != a_materials.rend(); ++it)
    {
        if (it->original)
        {
            auto restored = a_files.replace_file(it->path, *it->original);
            if (!restored.has_value())
            {
                a_error.operation += " / " + restored.try_error()->operation;
                hasRemainingMaterials = true;
            }
        }
        else
        {
            auto removed = a_files.remove(it->path);
            if (!removed.has_value())
            {
                a_error.operation += " / " + removed.try_error()->operation;
                hasRemainingMaterials = true;
            }
        }
    }
    if (hasRemainingMaterials)
    {
        return;
    }
    for (auto it = a_textures.rbegin(); it != a_textures.rend(); ++it)
    {
        auto removed = a_files.remove(it->sidecar);
        if (!removed.has_value())
        {
            a_error.operation += " / " + removed.try_error()->operation;
        }
        else if (!it->newImage.empty())
        {
            auto image = a_files.remove(it->source);
            if (!image.has_value())
            {
                a_error.operation += " / " + image.try_error()->operation;
            }
        }
    }
}
/// @brief 下位 Texture、Material、Model の順に公開し、失敗時は今回作った依存を戻す
/// 上位の Model が残った場合は、その依存先を残せるように呼出側が通知する
template <class PublishModels, class RollbackModels>
Result<void> publish_import(IFileSystem &a_files, const Path &a_root, std::string_view a_transactionId,
                            const ImportPlan &a_plan, PublishModels a_publish, RollbackModels a_rollback)
{
    std::size_t publishedTextures = 0;
    std::size_t publishedMaterials = 0;
    const TextureWrite *pendingImage = nullptr;
    const auto publish = [&]() -> Result<void>
    {
        for (const auto &texture : a_plan.textures)
        {
            if (!texture.newImage.empty())
            {
                auto written = publish_new_file(a_files, texture.source, texture.newImage, a_transactionId);
                if (!written.has_value())
                {
                    return written;
                }
                pendingImage = &texture;
            }
            auto imported = import_texture(a_files, a_root, texture.source, texture.assetId, texture.colorSpace);
            if (!imported.has_value())
            {
                return Result<void>::failure(*imported.try_error());
            }
            if (imported.try_value()->assetId != texture.assetId || imported.try_value()->colorSpace != texture.colorSpace)
            {
                return Result<void>::failure({ErrorCategory::InvalidState, "ObjImporter.texture_changed"});
            }
            ++publishedTextures;
            pendingImage = nullptr;
        }
        for (const auto &material : a_plan.materials)
        {
            const auto contents = std::as_bytes(std::span(material.text));
            if (material.original)
            {
                auto saved = a_files.replace_file(material.path, contents);
                if (!saved.has_value())
                {
                    return Result<void>::failure(*saved.try_error());
                }
            }
            else
            {
                auto saved = publish_new_file(a_files, material.path, contents, a_transactionId);
                if (!saved.has_value())
                {
                    return saved;
                }
            }
            ++publishedMaterials;
        }
        return a_publish();
    };

    auto result = [&]() -> Result<void>
    {
        try
        {
            return publish();
        }
        catch (const std::bad_alloc &)
        {
            return Result<void>::failure({ErrorCategory::PlatformFailure, "ObjImporter.publish_allocation"});
        }
    }();
    if (!result.has_value())
    {
        if (pendingImage)
        {
            // Metadata が他の更新から公開されたときは、参照先の PNG を回収しない
            auto sidecar = a_files.stat(pendingImage->sidecar);
            if (sidecar.has_value() && !*sidecar.try_value())
            {
                auto removed = a_files.remove(pendingImage->source);
                if (!removed.has_value())
                {
                    result.try_error()->operation += " / " + removed.try_error()->operation;
                }
            }
        }
        if (a_rollback(*result.try_error()))
        {
            rollback_import(a_files, std::span(a_plan.materials).first(publishedMaterials),
                            std::span(a_plan.textures).first(publishedTextures), *result.try_error());
        }
    }
    return result;
}

/// @brief 形式ごとに内容を読み、同じ計画と Rollback で Model と Material を公開する
Result<ImportedModel> import_model(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                   const std::function<Result<std::string>()> &a_generateId,
                                   ObjMaterialImport a_materialImport, bool a_isGlb,
                                   std::optional<SourceGeometry> a_prepared = std::nullopt)
{
    using ImportResult = Result<ImportedModel>;
    try
    {
        if (!a_generateId || !a_contentRoot.is_absolute() || !a_source.is_absolute() ||
            !has_extension(a_source, a_isGlb ? ".glb" : ".obj") ||
            (a_materialImport != ObjMaterialImport::KeepExisting && a_materialImport != ObjMaterialImport::FromSource))
        {
            return ImportResult::failure({ErrorCategory::InvalidArgument,
                                          a_isGlb ? "GlbImporter.source_arguments" : "ObjImporter.source_arguments"});
        }
        // GLB から借りた埋め込み PNG を、全依存の公開が終わるまで保持する
        std::optional<Assimp::Importer> glbImporter;
        auto parsed = a_prepared ? Result<SourceGeometry>::success(std::move(*a_prepared))
            : a_isGlb ? parse_glb(a_files, a_contentRoot, a_source, glbImporter.emplace())
                      : parse_obj(a_files, a_contentRoot, a_source);
        if (!parsed.has_value())
        {
            return ImportResult::failure(*parsed.try_error());
        }
        const auto modelStem = a_isGlb ? a_source.stem() + ".glb" : a_source.stem();
        auto modelPath = a_source.parent().join(modelStem + ".cuemodel");
        if (!modelPath.has_value())
        {
            return ImportResult::failure(*modelPath.try_error());
        }
        auto loaded = AssetCatalog::load(a_files, a_contentRoot);
        if (!loaded.has_value())
        {
            return ImportResult::failure(*loaded.try_error());
        }
        const auto &catalog = *loaded.try_value();
        const auto models = catalog.models();
        const auto prior = std::ranges::find_if(models, [&](const ModelAsset &a_model)
        { return a_model.source.utf8() == modelPath.try_value()->utf8(); });
        const auto *previous = prior != models.end() ? &*prior : nullptr;
        if (!previous)
        {
            const auto exists = a_files.exists(*modelPath.try_value());
            if (!exists.has_value())
            {
                return ImportResult::failure(*exists.try_error());
            }
            if (*exists.try_value())
            {
                return ImportResult::failure({ErrorCategory::InvalidArgument, "ObjImporter.model_destination_exists"});
            }
        }

        auto meshId = previous ? Result<std::string>::success(previous->assetId) : reserve_id(catalog, a_generateId);
        if (!meshId.has_value())
        {
            return ImportResult::failure(*meshId.try_error());
        }
        auto &source = *parsed.try_value();
        auto assigned = assign_slot_ids(source, *meshId.try_value(), a_isGlb);
        if (!assigned.has_value())
        {
            return ImportResult::failure(*assigned.try_error());
        }
        auto mapped = a_isGlb ? Result<void>::success() : preserve_default_slot(source, previous);
        if (!mapped.has_value())
        {
            return ImportResult::failure(*mapped.try_error());
        }

        ModelAsset model{meshId.take_value(), modelPath.take_value(), std::nullopt, std::move(source.meshes), {}};
        model.isSkinned = source.mesh.skin() != nullptr;
        if (previous)
        {
            if (model.isSkinned && !previous->lodLevels.empty())
            {
                return ImportResult::failure({ErrorCategory::InvalidArgument, "GlbImporter.skinned_lod_settings"});
            }
            model.lodLevels = previous->lodLevels;
        }
        ImportPlan plan;
        plan.reservedIds.push_back(model.assetId);
        const auto previousSlots = previous ? std::span(previous->materialSlots) : std::span<const ModelMaterialSlot>{};
        const auto legacyDefault = previous ? previous->materialAssetId : std::nullopt;
        const auto oldDefault = std::ranges::find(previousSlots, "default", &ModelMaterialSlot::id);
        const bool isSingle = source.materials.size() == 1;
        // 元 File の並びが変わっても、永続 Slot ID 順で新規依存を予約する
        std::ranges::sort(source.materials, std::less<>{}, &SourceMaterial::id);
        for (const auto &material : source.materials)
        {
            const auto matched = std::ranges::find(previousSlots, material.id, &ModelMaterialSlot::id);
            std::optional<ModelMaterialSlot> existing;
            if (matched != previousSlots.end())
            {
                existing.emplace(*matched);
                if (a_materialImport == ObjMaterialImport::FromSource && material.id != "default" &&
                    oldDefault != previousSlots.end() && oldDefault->materialAssetId &&
                    existing->materialAssetId == oldDefault->materialAssetId)
                {
                    // V1 の共通割当てを複製した Slot には個別の Material を割り当て、元の既定値を残す
                    existing->materialAssetId.reset();
                }
            }
            // V1 には元 MTL 名がない。通常再 Import では旧共通割当てを新しい全範囲へ保持する
            const auto legacy = (material.id == "default" || a_materialImport == ObjMaterialImport::KeepExisting)
                ? legacyDefault : std::nullopt;
            auto slot = plan_material(a_files, catalog, a_source, modelStem, material, existing ? &*existing : nullptr,
                                      legacy, isSingle && !previous, a_materialImport, a_generateId, plan);
            if (!slot.has_value())
            {
                return ImportResult::failure(*slot.try_error());
            }
            model.materialSlots.push_back(slot.take_value());
        }

        ImportedModel imported{model.assetId,
                               isSingle ? model.materialSlots.front().materialAssetId : std::nullopt};
        for (const auto &slot : previousSlots)
        {
            if (std::ranges::find(model.materialSlots, slot.id, &ModelMaterialSlot::id) == model.materialSlots.end())
            {
                // 消した使用範囲を戻したときに、以前編集した Slot の割当てを復元できるようにする
                model.materialSlots.push_back(slot);
            }
        }
        if (legacyDefault &&
            std::ranges::find(model.materialSlots, "default", &ModelMaterialSlot::id) == model.materialSlots.end())
        {
            model.materialSlots.push_back({"default", "Default", legacyDefault});
        }
        auto ordered = optimize_model_sections(source.mesh, model, plan);
        if (!ordered.has_value())
        {
            return ImportResult::failure(*ordered.try_error());
        }
        if (previous && a_isGlb)
        {
            auto retargeted = restore_retargeted_animation(a_files, catalog, model, source.mesh);
            if (!retargeted.has_value())
            {
                return ImportResult::failure(*retargeted.try_error());
            }
        }
        auto bytes = encode_model_asset(model, source.mesh);
        if (!bytes.has_value())
        {
            return ImportResult::failure(*bytes.try_error());
        }
        auto published = publish_import(a_files, a_contentRoot, model.assetId, plan, [&]
        {
            return publish_model_file(a_files, model, *bytes.try_value(), previous != nullptr);
        }, [](Error &) { return true; });
        return published.has_value() ? ImportResult::success(std::move(imported))
                                     : ImportResult::failure(*published.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return ImportResult::failure({ErrorCategory::PlatformFailure, "ObjImporter.allocation"});
    }
}

/// @brief Skin の頂点と Track を分割せず、通常の Model Import と同じ ID で Scene Part を公開する
Result<ImportedModelScene> import_skinned_scene(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                                const std::function<Result<std::string>()> &a_generateId,
                                                const ModelSceneImportBudget &a_budget, SourceGeometry a_geometry)
{
    using SceneResult = Result<ImportedModelScene>;
    const auto &mesh = a_geometry.mesh;
    if (mesh.positions().size() > a_budget.maxPartVertices || mesh.index_count() > a_budget.maxPartIndices)
    {
        return SceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.skinned_part_budget"});
    }
    const auto indexWidth = mesh.index_format() == MeshIndexFormat::Uint16 ? sizeof(std::uint16_t) : sizeof(std::uint32_t);
    auto bytes = mesh.positions().size_bytes() + mesh.normals().size_bytes() + mesh.uv0().size_bytes() +
                 mesh.index_count() * indexWidth + mesh.skin()->vertices.size() * sizeof(SkinVertex) +
                 mesh.skin()->joints.size() * sizeof(SkeletalJointDesc);
    for (const auto &clip : mesh.skin()->clips)
    {
        bytes += sizeof(AnimationClipDesc) + clip.name.size() + clip.tracks.size() * sizeof(AnimationTrackDesc);
        for (const auto &track : clip.tracks)
        {
            bytes += (track.translations.size() + track.scales.size()) * sizeof(AnimationKey<math::float3>) +
                     track.rotations.size() * sizeof(AnimationKey<math::floatQuaternion>) +
                     (track.translationCurve.tangents.size() + track.scaleCurve.tangents.size()) *
                         sizeof(AnimationTangents<math::float3>) +
                     track.rotationCurve.tangents.size() * sizeof(AnimationTangents<math::floatQuaternion>);
        }
    }
    if (bytes > a_budget.maxDecodedBytes)
    {
        return SceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.decoded_budget"});
    }
    auto imported = import_model(a_files, a_contentRoot, a_source, a_generateId, ObjMaterialImport::KeepExisting, true,
                                 std::move(a_geometry));
    if (!imported.has_value())
    {
        return SceneResult::failure(*imported.try_error());
    }
    auto name = a_source.stem();
    return SceneResult::success({name, {{name, std::move(imported.try_value()->meshId)}}, {}});
}

struct SceneModelWrite final
{
    ModelAsset asset;
    std::vector<std::byte> bytes;
    std::optional<std::vector<std::byte>> original;
    std::size_t originalMeshCount = 0;
};

/// @brief 静的 Part と編集可能な Part の永続名を分け、長い元 File 名を短縮する
std::string scene_asset_stem(const Path &a_source, bool a_preserveNodes)
{
    const auto filename = a_source.filename();
    auto stem = filename.size() <= 170 ? filename : "scene-" + stable_id("scene", filename);
    if (a_preserveNodes)
    {
        stem += "-nodes";
    }
    return stem;
}

/// @brief 生成済み Part と元 Node の対応表を読む。旧版からの移行時は空で返す
Result<sceneNodeLayout> read_node_layout(IFileSystem &a_files, const Path &a_path)
{
    using layoutResult = Result<sceneNodeLayout>;
    auto exists = a_files.exists(a_path);
    if (!exists.has_value())
    {
        return layoutResult::failure(*exists.try_error());
    }
    if (!*exists.try_value())
    {
        return layoutResult::success({});
    }
    auto bytes = a_files.read_all(a_path, k_maxModelBytes);
    if (!bytes.has_value())
    {
        return layoutResult::failure(*bytes.try_error());
    }
    const auto &value = *bytes.try_value();
    std::string_view text(reinterpret_cast<const char *>(value.data()), value.size());
    if (text.ends_with('\n'))
    {
        text.remove_suffix(1);
    }
    constexpr std::string_view k_part = "part=";
    const auto invalid = []
    {
        return layoutResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.node_layout_invalid"});
    };
    sceneNodeLayout layout;
    std::set<std::string, std::less<>> parts;
    std::set<std::string, std::less<>> nodes;
    std::string_view lastNode;
    bool headerRead = false;
    for (const auto row : text | std::views::split('\n'))
    {
        std::string_view line(row.begin(), row.end());
        if (line.ends_with('\r'))
        {
            line.remove_suffix(1);
        }
        if (!headerRead)
        {
            if (line != "version=1")
            {
                return invalid();
            }
            headerRead = true;
            continue;
        }
        if (line.starts_with(k_part))
        {
            const auto id = line.substr(k_part.size());
            if ((!layout.empty() && layout.back().nodes.empty()) || !is_valid_uuid_text(id) ||
                !parts.emplace(id).second)
            {
                return invalid();
            }
            layout.push_back({std::string(id), {}});
        }
        else
        {
            // 一つの Node が複数 Part に分かれる場合だけ、隣接する行に同じ ID を許す
            if (layout.empty() || layout.back().nodes.size() == k_maxPartMeshes || !is_valid_uuid_text(line) ||
                (line == lastNode ? !layout.back().nodes.empty() : !nodes.emplace(line).second))
            {
                return invalid();
            }
            layout.back().nodes.emplace_back(line);
            lastNode = line;
        }
    }
    return layout.empty() || layout.back().nodes.empty() ? invalid() : layoutResult::success(std::move(layout));
}

/// @brief Scene の Object 名に使える短い表示名を得る。永続 File 名や Material の照合には使わない
std::string scene_display_name(std::string a_stem)
{
    const auto first = a_stem.find_first_not_of(' ');
    if (first == std::string::npos || a_stem.size() > 220 || !is_valid_utf8_text(a_stem) ||
        std::ranges::any_of(a_stem, [](unsigned char a_char) { return a_char < 0x20 || a_char == 0x7f; }))
    {
        return "Imported Model";
    }
    return a_stem.substr(first, a_stem.find_last_not_of(' ') - first + 1);
}

/// @brief Scene の生成済み Part を同じ名前で識別し、他の場面から参照中の Asset ID を継承する
Result<SceneModelWrite> plan_scene_model(IFileSystem &a_files, const AssetCatalog &a_catalog, Path a_path,
                                        std::size_t &a_remainingBackupBytes, ImportPlan &a_plan,
                                        const std::function<Result<std::string>()> &a_generateId)
{
    using writeResult = Result<SceneModelWrite>;
    SceneModelWrite write;
    write.asset.source = std::move(a_path);
    const auto models = a_catalog.models();
    const auto previous = std::ranges::find_if(models, [&](const ModelAsset &a_asset)
    { return a_asset.source.utf8() == write.asset.source.utf8(); });
    if (previous != models.end())
    {
        auto bytes = a_files.read_all(previous->source, (std::min)(a_remainingBackupBytes, k_maxModelBytes));
        if (!bytes.has_value())
        {
            return writeResult::failure(*bytes.try_error());
        }
        a_remainingBackupBytes -= bytes.try_value()->size();
        write.asset.assetId = previous->assetId;
        write.asset.lodLevels = previous->lodLevels;
        write.original = bytes.take_value();
        write.originalMeshCount = previous->meshes.size();
    }
    else
    {
        auto exists = a_files.exists(write.asset.source);
        if (!exists.has_value())
        {
            return writeResult::failure(*exists.try_error());
        }
        if (*exists.try_value())
        {
            return writeResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.model_destination_exists"});
        }
        auto id = reserve_id(a_catalog, a_generateId, a_plan.reservedIds);
        if (!id.has_value())
        {
            return writeResult::failure(*id.try_error());
        }
        write.asset.assetId = id.take_value();
    }
    a_plan.reservedIds.push_back(write.asset.assetId);
    return writeResult::success(std::move(write));
}

/// @brief 全 Model の置換を一つの Texture／Material 計画として公開する
Result<void> publish_scene(IFileSystem &a_files, const Path &a_root, std::span<const SceneModelWrite> a_models,
                            const ImportPlan &a_plan, const std::optional<Path> &a_layoutPath,
                            std::string_view a_layout, bool a_hasPreviousLayout)
{
    std::size_t published = 0;
    return publish_import(a_files, a_root, a_models.front().asset.assetId, a_plan, [&]() -> Result<void>
    {
        for (const auto &model : a_models)
        {
            auto saved = publish_model_file(a_files, model.asset, model.bytes, model.original.has_value());
            if (!saved.has_value())
            {
                return saved;
            }
            ++published;
        }
        if (a_layoutPath)
        {
            // 全 Part の公開後に対応表を置換する。対応表の保存失敗も既存の Rollback へ渡す
            const auto bytes = std::as_bytes(std::span(a_layout));
            if (a_hasPreviousLayout)
            {
                const auto saved = a_files.replace_file(*a_layoutPath, bytes);
                return saved.has_value() ? Result<void>::success() : Result<void>::failure(*saved.try_error());
            }
            return publish_new_file(a_files, *a_layoutPath, bytes, a_models.front().asset.assetId);
        }
        return Result<void>::success();
    }, [&](Error &a_error)
    {
        bool allRestored = true;
        for (const auto &model : a_models.first(published) | std::views::reverse)
        {
            const auto recordError = [&](const Error *a_failure)
            {
                if (a_failure)
                {
                    a_error.operation += " / " + a_failure->operation;
                    allRestored = false;
                }
            };
            if (model.original)
            {
                const auto restored = a_files.replace_file(model.asset.source, *model.original);
                recordError(restored.try_error());
            }
            else
            {
                const auto removed = a_files.remove(model.asset.source);
                recordError(removed.try_error());
            }
        }
        return allRestored;
    });
}

/// @brief Part の全 Payload と共有 Material を検証してから Content への反映を始める
Result<ImportedModelScene> save_scene_geometry(IFileSystem &a_files, const Path &a_root, const Path &a_source,
                                              SceneGeometry a_geometry, std::vector<ImportedSceneNode> a_nodes,
                                              const ModelSceneImportBudget &a_budget,
                                              const std::function<Result<std::string>()> &a_generateId,
                                              std::string_view a_stem, const std::optional<Path> &a_layoutPath,
                                              const sceneNodeLayout &a_previous)
{
    using sceneResult = Result<ImportedModelScene>;
    auto loaded = AssetCatalog::load(a_files, a_root);
    if (!loaded.has_value())
    {
        return sceneResult::failure(*loaded.try_error());
    }
    const auto &catalog = *loaded.try_value();
    const std::string stem(a_stem);
    ImportedModelScene imported{scene_display_name(a_source.stem()), {}, std::move(a_nodes)};
    if (a_previous.size() > a_geometry.parts.size())
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.node_layout_changed"});
    }
    if (a_layoutPath && a_previous.empty())
    {
        const auto parent = a_source.parent();
        const auto prefix = stem + "-part-";
        constexpr std::string_view k_extension = ".cuemodel";
        const auto missingPage = [&](const ModelAsset &a_asset)
        {
            const auto name = a_asset.source.filename();
            if (!name.starts_with(prefix) || !name.ends_with(k_extension) ||
                a_asset.source.parent().utf8() != parent.utf8())
            {
                return false;
            }
            const auto label = std::string_view(name).substr(prefix.size(), name.size() - prefix.size() -
                                                          k_extension.size());
            std::size_t ordinal = 0;
            const auto parsed = std::from_chars(label.data(), label.data() + label.size(), ordinal);
            return parsed.ec == std::errc{} && parsed.ptr == label.data() + label.size() &&
                ordinal > a_geometry.parts.size();
        };
        if (std::ranges::any_of(catalog.models(), missingPage))
        {
            return sceneResult::failure({ErrorCategory::InvalidArgument,
                                         "SceneImporter.node_layout_needs_original_fbx"});
        }
    }
    ImportPlan plan;
    std::vector<SceneModelWrite> writes;
    writes.reserve(a_geometry.parts.size());
    imported.parts.reserve(a_geometry.parts.size());
    auto remainingBackupBytes = a_budget.maxDecodedBytes;
    for (std::size_t index = 0; index < a_geometry.parts.size(); ++index)
    {
        const auto number = std::to_string(index + 1);
        const auto suffix = std::string(4 - number.size(), '0') + number;
        auto path = a_source.parent().join(stem + "-part-" + suffix + ".cuemodel");
        if (!path.has_value())
        {
            return sceneResult::failure(*path.try_error());
        }
        auto write = plan_scene_model(a_files, catalog, path.take_value(), remainingBackupBytes, plan, a_generateId);
        if (!write.has_value())
        {
            return sceneResult::failure(*write.try_error());
        }
        writes.push_back(write.take_value());
        imported.parts.push_back({imported.name + " Part " + number, writes.back().asset.assetId});
    }

    std::map<std::string, ModelMaterialSlot, std::less<>> slots;
    std::set<std::string, std::less<>> slotIds;
    const auto materials = catalog.materials();
    const auto &sceneId = writes.front().asset.assetId;
    for (auto &[key, material] : a_geometry.materials)
    {
        material.id = stable_id(sceneId, key);
        if (!slotIds.emplace(material.id).second)
        {
            return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.material_slot_collision"});
        }
        const auto path = a_source.parent().join(stem + '-' + material.id + ".cuemat");
        if (!path.has_value())
        {
            return sceneResult::failure(*path.try_error());
        }
        const auto previous = std::ranges::find_if(materials, [&](const MaterialAsset &a_asset)
        { return a_asset.source.utf8() == path.try_value()->utf8(); });
        std::optional<ModelMaterialSlot> existing;
        if (previous != materials.end())
        {
            existing.emplace(material.id, material.name, previous->assetId);
        }
        // Material Asset を先に一度だけ計画し、同じ元 Material を参照する Part 間で共有する
        constexpr auto k_keep = ObjMaterialImport::KeepExisting;
        auto slot = plan_material(a_files, catalog, a_source, stem, material, existing ? &*existing : nullptr,
                                  std::nullopt, false, k_keep, a_generateId, plan);
        if (!slot.has_value())
        {
            return sceneResult::failure(*slot.try_error());
        }
        slots.emplace(key, slot.take_value());
    }

    std::string nodeLayoutText = "version=1\n";
    for (std::size_t index = 0; index < writes.size(); ++index)
    {
        auto &part = a_geometry.parts[index];
        auto &write = writes[index];
        if (a_layoutPath)
        {
            nodeLayoutText += "part=" + write.asset.assetId + '\n';
        }
        const auto *previous = index < a_previous.size() ? &a_previous[index] : nullptr;
        if ((previous && (previous->assetId != write.asset.assetId ||
                         previous->nodes.size() != write.originalMeshCount ||
                         previous->nodes.size() > part.nodeIndices.size())) ||
            (!previous && !a_previous.empty() && write.original))
        {
            return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.node_layout_changed"});
        }
        for (const auto &key : part.materialKeys)
        {
            write.asset.materialSlots.push_back(slots.at(key));
        }
        for (std::size_t meshIndex = 0; meshIndex < part.meshes.size(); ++meshIndex)
        {
            for (auto &subMesh : part.meshes[meshIndex].submeshes)
            {
                subMesh.materialSlotId = slots.at(subMesh.materialSlotId).id;
            }
            if (!imported.nodes.empty())
            {
                auto &node = imported.nodes[part.nodeIndices[meshIndex]];
                if (previous && meshIndex < previous->nodes.size() && previous->nodes[meshIndex] != node.sourceId)
                {
                    return sceneResult::failure({ErrorCategory::InvalidArgument,
                                                 "SceneImporter.node_layout_changed:" + node.name});
                }
                node.meshes.push_back({write.asset.assetId, static_cast<std::uint32_t>(meshIndex)});
                nodeLayoutText += node.sourceId + '\n';
            }
        }
        write.asset.meshes = std::move(part.meshes);
        auto mesh = build_mesh(std::move(part.descriptor), std::move(part.indices));
        if (!mesh.has_value())
        {
            return sceneResult::failure(*mesh.try_error());
        }
        auto ordered = optimize_model_sections(*mesh.try_value(), write.asset, plan);
        if (!ordered.has_value())
        {
            return sceneResult::failure(*ordered.try_error());
        }
        auto encoded = encode_model_asset(write.asset, *mesh.try_value());
        if (!encoded.has_value())
        {
            return sceneResult::failure(*encoded.try_error());
        }
        // 対応表を持たない旧版の Part は、元の FBX から同じ配置を再現できた場合だけ移行する
        if (a_layoutPath && a_previous.empty() && write.original && *write.original != *encoded.try_value())
        {
            return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.node_layout_needs_original_fbx"});
        }
        write.bytes = encoded.take_value();
    }
    if (nodeLayoutText.size() > k_maxModelBytes)
    {
        return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.node_layout_budget"});
    }
    const auto published = publish_scene(a_files, a_root, writes, plan, a_layoutPath, nodeLayoutText,
                                         !a_previous.empty());
    return published.has_value() ? sceneResult::success(std::move(imported))
                                 : sceneResult::failure(*published.try_error());
}
} // namespace

Result<ImportedModel> import_obj_model(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                      const std::function<Result<std::string>()> &a_generateId,
                                      ObjMaterialImport a_materialImport)
{
    return import_model(a_files, a_contentRoot, a_source, a_generateId, a_materialImport, false);
}

Result<ImportedModel> import_glb_model(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                      const std::function<Result<std::string>()> &a_generateId,
                                      ObjMaterialImport a_materialImport)
{
    return import_model(a_files, a_contentRoot, a_source, a_generateId, a_materialImport, true);
}

Result<ImportedModelScene> import_model_scene(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                            const std::function<Result<std::string>()> &a_generateId,
                                            const ModelSceneImportBudget &a_budget, FbxAnimationImport a_animation,
                                            bool a_preserveNodes)
{
    using sceneResult = Result<ImportedModelScene>;
    try
    {
        const bool isObj = has_extension(a_source, ".obj");
        const bool isFbx = has_extension(a_source, ".fbx");
        const bool isGlb = has_extension(a_source, ".glb");
        if ((!isObj && !isFbx && !isGlb) || !a_generateId || a_budget.maxSourceBytes == 0 ||
            (a_animation != FbxAnimationImport::Reject && (a_animation != FbxAnimationImport::Ignore || !isFbx)) ||
            (a_preserveNodes && !isFbx) ||
            a_budget.maxDecodedBytes == 0 || a_budget.maxPartVertices < 3 || a_budget.maxPartVertices > k_maxVertices ||
            a_budget.maxPartIndices < 3 || a_budget.maxPartIndices > k_maxIndices ||
            a_budget.maxParts == 0)
        {
            return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.arguments"});
        }
        const auto info = inspect_source(a_files, a_contentRoot, a_source);
        if (!info.has_value())
        {
            return sceneResult::failure(*info.try_error());
        }
        if (info.try_value()->size == 0 || info.try_value()->size > a_budget.maxSourceBytes)
        {
            return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.source_budget"});
        }
        // GLB の元 Bytes は IO Adapter と Assimp の後まで保持する
        std::vector<std::byte> sourceBytes;
        Assimp::Importer importer;
        const aiScene *scene = nullptr;
        ObjIo *sourceIo = nullptr;
        if (isGlb)
        {
            auto bytes = a_files.read_all(a_source, a_budget.maxSourceBytes);
            if (!bytes.has_value())
            {
                return sceneResult::failure(*bytes.try_error());
            }
            sourceBytes = bytes.take_value();
            detail::GlbSkinSource skin;
            const auto opened = detail::open_glb(importer, sourceBytes, skin);
            if (!opened.has_value())
            {
                return sceneResult::failure(*opened.try_error());
            }
            scene = *opened.try_value();
            if (!skin.joints.empty())
            {
                auto geometry = read_glb_geometry(*scene, skin);
                if (!geometry.has_value())
                {
                    return sceneResult::failure(*geometry.try_error());
                }
                return import_skinned_scene(a_files, a_contentRoot, a_source, a_generateId, a_budget,
                                            geometry.take_value());
            }
        }
        else
        {
            auto io = std::make_unique<ObjIo>(a_files, a_contentRoot, a_source, a_budget.maxSourceBytes, isObj);
            sourceIo = io.get();
            importer.SetIOHandler(io.release());
            if (isFbx)
            {
                // Assimp の軸補正を止め、単位を含めた一回の補正を全 Node の親に適用する
                importer.SetPropertyBool(AI_CONFIG_IMPORT_FBX_IGNORE_UP_DIRECTION, true);
            }
            constexpr unsigned int flags = aiProcess_Triangulate | aiProcess_JoinIdenticalVertices |
                                           aiProcess_GenNormals | aiProcess_FlipUVs | aiProcess_ValidateDataStructure;
            scene = importer.ReadFile(a_source.utf8(), flags);
            if (sourceIo->error())
            {
                return sceneResult::failure(*sourceIo->error());
            }
        }
        if (!scene || !scene->mRootNode || !scene->HasMeshes() || !scene->HasMaterials())
        {
            return sceneResult::failure({ErrorCategory::InvalidArgument,
                                         std::string("SceneImporter.read:") + importer.GetErrorString()});
        }
        // 静的 FBX は Node Transform だけを使い、Animation の Keyframe は評価しない
        if (scene->HasAnimations() && a_animation == FbxAnimationImport::Reject)
        {
            return sceneResult::failure({ErrorCategory::InvalidArgument, "SceneImporter.static_scene_required"});
        }
        const auto basis = isFbx ? fbx_basis(*scene) : Result<aiMatrix4x4>::success({});
        if (!basis.has_value())
        {
            return sceneResult::failure(*basis.try_error());
        }
        auto source = collect_scene_meshes(*scene, *basis.try_value(), a_budget.maxDecodedBytes, a_preserveNodes);
        if (!source.has_value())
        {
            return sceneResult::failure(*source.try_error());
        }
        const auto stem = scene_asset_stem(a_source, a_preserveNodes);
        std::optional<Path> layoutPath;
        sceneNodeLayout previous;
        if (a_preserveNodes)
        {
            auto path = a_source.parent().join(stem + ".cuenodes");
            if (!path.has_value())
            {
                return sceneResult::failure(*path.try_error());
            }
            layoutPath = path.take_value();
            auto read = read_node_layout(a_files, *layoutPath);
            if (!read.has_value())
            {
                return sceneResult::failure(*read.try_error());
            }
            previous = read.take_value();
            if (!previous.empty())
            {
                auto ordered = order_scene_meshes(*source.try_value(), previous);
                if (!ordered.has_value())
                {
                    return sceneResult::failure(*ordered.try_error());
                }
            }
        }
        auto geometry = split_scene(*source.try_value(), [&](unsigned int a_index)
        {
            return isGlb ? read_glb_material(*scene, a_index)
                         : read_material(a_files, a_contentRoot, a_source, *sourceIo, *scene->mMaterials[a_index],
                                         isObj && a_index == 0, isFbx);
        }, a_budget, previous);
        if (!geometry.has_value())
        {
            return sceneResult::failure(*geometry.try_error());
        }
        return save_scene_geometry(a_files, a_contentRoot, a_source, geometry.take_value(),
                                   std::move(source.try_value()->nodes), a_budget, a_generateId, stem, layoutPath,
                                   previous);
    }
    catch (const std::bad_alloc &)
    {
        return sceneResult::failure({ErrorCategory::PlatformFailure, "SceneImporter.allocation"});
    }
}
} // namespace cue

#include <Assets/ModelAsset.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <new>
#include <type_traits>
#include <utility>

#include <Foundation/Utf8.h>
#include <Foundation/Uuid.h>
#include <Platform/FileSystem.h>

#include "ModelAssetFormat.h"
#include "ModelSkinFormat.h"

namespace cue
{
namespace
{
constexpr std::string_view k_magicV1 = "CUEMODL1";
constexpr std::string_view k_magicV2 = "CUEMODL2";
constexpr std::string_view k_magicV3 = "CUEMODL3";
constexpr std::string_view k_magicV4 = "CUEMODL4";
constexpr std::string_view k_magicV5 = "CUEMODL5";
constexpr std::string_view k_magicV6 = "CUEMODL6";
constexpr std::size_t k_idSize = 36;
constexpr std::size_t k_modelIdOffset = 8;
constexpr std::size_t k_materialIdOffset = 44;
constexpr std::size_t k_vertexCountOffset = 80;
constexpr std::size_t k_indexCountOffset = 84;
constexpr std::size_t k_attributesOffset = 88;
constexpr std::size_t k_indexWidthOffset = 92;
constexpr std::size_t k_metadataSizeOffset = 96;
constexpr std::size_t k_meshCountOffset = 100;
constexpr std::size_t k_slotCountOffset = 104;
constexpr std::size_t k_lodLevelCountOffset = 108;
constexpr std::size_t k_lodLevelBytes = 2 * sizeof(float);
constexpr std::size_t k_lodLevelWithWeldBytes = k_lodLevelBytes + sizeof(std::uint32_t);
constexpr std::size_t k_maxMetadataSize = 4 * 1024 * 1024;
constexpr std::size_t k_maxNameBytes = 1024;
constexpr std::uint32_t k_maxParts = 65536;
constexpr std::uint32_t k_normal = 1;
constexpr std::uint32_t k_uv0 = 2;
constexpr std::size_t k_skinHeaderBytes = 2 * sizeof(std::uint32_t);
constexpr std::size_t k_skinVertexBytes = 4 * (sizeof(std::uint16_t) + sizeof(float));
constexpr std::size_t k_skinJointBytes = 2 * sizeof(std::uint32_t) + 26 * sizeof(float);
constexpr std::size_t k_skinClipBytes = sizeof(std::uint32_t) + sizeof(float);
constexpr std::size_t k_skinTrackBytes = 3 * sizeof(std::uint32_t);
static_assert(sizeof(float) == sizeof(std::uint32_t) && std::numeric_limits<float>::is_iec559);

/// @brief Native の Alignment と Byte Order に依存せず整数を取得する
std::uint32_t read_number(std::span<const std::byte> a_bytes, std::size_t a_offset, std::size_t a_width = 4) noexcept
{
    std::uint32_t value = 0;
    for (std::size_t index = 0; index < a_width; ++index)
        value |= std::uint32_t{std::to_integer<unsigned char>(a_bytes[a_offset + index])} << (index * 8);
    return value;
}

/// @brief 整数を指定の要素幅で Little Endian に追加する
void append_number(std::vector<std::byte> &a_bytes, std::uint32_t a_number, std::size_t a_width = 4)
{
    for (std::size_t index = 0; index < a_width; ++index)
        a_bytes.push_back(static_cast<std::byte>((a_number >> (index * 8)) & 0xffu));
}

/// @brief 文字列を終端文字を加えず Header へ追加する
void append_text(std::vector<std::byte> &a_bytes, std::string_view a_text)
{
    const auto bytes = std::as_bytes(std::span(a_text));
    a_bytes.insert(a_bytes.end(), bytes.begin(), bytes.end());
}

/// @brief 32 bit 項目の積を 64 bit で計算し、Geometry の必要量を返す
std::uint64_t geometry_size(std::uint32_t a_vertices, std::uint32_t a_indices, std::uint32_t a_attributes,
                            std::uint32_t a_indexWidth) noexcept
{
    const auto vertexWidth = 12u + ((a_attributes & k_normal) ? 12u : 0u) + ((a_attributes & k_uv0) ? 8u : 0u);
    return std::uint64_t{a_vertices} * vertexWidth + std::uint64_t{a_indices} * a_indexWidth;
}

/// @brief 固定 Header の Magic を入力範囲内で照合する
bool has_magic(std::span<const std::byte> a_bytes, std::string_view a_magic) noexcept
{
    return a_bytes.size() >= a_magic.size() && std::memcmp(a_bytes.data(), a_magic.data(), a_magic.size()) == 0;
}

/// @brief 拡張 Header のある Model は Geometry の手前に検証すべき Metadata を持つ
[[nodiscard]] bool has_metadata(std::span<const std::byte> a_bytes) noexcept
{
    return has_magic(a_bytes, k_magicV2) || has_magic(a_bytes, k_magicV3) || has_magic(a_bytes, k_magicV4) ||
           has_magic(a_bytes, k_magicV5) || has_magic(a_bytes, k_magicV6);
}

/// @brief 名称は UTF-8 とし、制御文字を Tool や表示用 Protocol へ渡さない
bool is_model_name(std::string_view a_name) noexcept
{
    if (a_name.size() > k_maxNameBytes || !is_valid_utf8_text(a_name))
        return false;
    unsigned char previous = 0;
    for (const unsigned char character : a_name)
    {
        if (character < 0x20 || character == 0x7f || (previous == 0xc2 && character <= 0x9f))
            return false;
        previous = character;
    }
    return true;
}

/// @brief V2 は文字数でなく UTF-8 Byte 数を各文字列の前に置く
void append_string(std::vector<std::byte> &a_bytes, std::string_view a_text)
{
    append_number(a_bytes, static_cast<std::uint32_t>(a_text.size()));
    append_text(a_bytes, a_text);
}

/// @brief V1・V2 は同じ SoA の Geometry を採用し、Index 値を Model 全体で解釈する
void append_geometry(std::vector<std::byte> &a_bytes, const MeshData &a_mesh)
{
    const auto addFloat = [&](float a_value) { append_number(a_bytes, std::bit_cast<std::uint32_t>(a_value)); };
    const auto addVector3 = [&](const math::float3 &a_value)
    {
        addFloat(a_value.x);
        addFloat(a_value.y);
        addFloat(a_value.z);
    };
    std::ranges::for_each(a_mesh.positions(), addVector3);
    std::ranges::for_each(a_mesh.normals(), addVector3);
    for (const auto &uv : a_mesh.uv0())
    {
        addFloat(uv.x);
        addFloat(uv.y);
    }
    for (const auto index : a_mesh.indices16())
        append_number(a_bytes, index, 2);
    for (const auto index : a_mesh.indices32())
        append_number(a_bytes, index);
}

struct ValidatedMetadata final
{
    std::map<std::string_view, std::uint32_t, std::less<>> slots;
    std::size_t byteCount = 0;
};

/// @brief 同じ検証を Encode と Header 読み込みで使い、Geometry の全範囲を一度ずつ割り当てる
Result<ValidatedMetadata> validate_metadata(const ModelAsset &a_asset, std::uint32_t a_vertices,
                                           std::uint32_t a_indices)
{
    using R = Result<ValidatedMetadata>;
    if (a_asset.materialAssetId || a_asset.meshes.empty() || a_asset.materialSlots.empty() ||
        a_asset.meshes.size() > k_maxParts || a_asset.materialSlots.size() > k_maxModelMaterialSlots)
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.metadata"});
    if (!is_valid_model_lod_levels(a_asset.lodLevels) || (a_asset.isSkinned && !a_asset.lodLevels.empty()))
    {
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.lod_levels"});
    }

    ValidatedMetadata result;
    const auto levelBytes = model_asset_format_version(a_asset) == 4u ? k_lodLevelWithWeldBytes : k_lodLevelBytes;
    result.byteCount = a_asset.lodLevels.size() * levelBytes;
    for (const auto &slot : a_asset.materialSlots)
    {
        if (!is_valid_model_material_slot_id(slot.id) || !is_model_name(slot.name) ||
            (slot.materialAssetId &&
             (!is_valid_uuid_text(*slot.materialAssetId) || *slot.materialAssetId == a_asset.assetId)) ||
            !result.slots.emplace(slot.id, static_cast<std::uint32_t>(result.slots.size())).second)
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.material_slot"});
        result.byteCount += 2 * sizeof(std::uint32_t) + slot.id.size() + slot.name.size() + k_idSize;
        if (result.byteCount > k_maxMetadataSize)
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.metadata_size"});
    }

    std::uint32_t nextVertex = 0;
    std::uint32_t nextIndex = 0;
    for (const auto &mesh : a_asset.meshes)
    {
        if (!is_model_name(mesh.name) || mesh.firstVertex != nextVertex || mesh.vertexCount == 0 ||
            mesh.vertexCount > a_vertices - nextVertex || mesh.submeshes.empty() ||
            mesh.submeshes.size() > (k_maxMetadataSize - result.byteCount) / (3 * sizeof(std::uint32_t)))
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.mesh_range"});
        nextVertex += mesh.vertexCount;
        result.byteCount += 4 * sizeof(std::uint32_t) + mesh.name.size() +
                            3 * sizeof(std::uint32_t) * mesh.submeshes.size();
        if (result.byteCount > k_maxMetadataSize)
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.metadata_size"});
        for (const auto &part : mesh.submeshes)
        {
            if (part.firstIndex != nextIndex || part.indexCount == 0 || part.indexCount % 3 != 0 ||
                part.indexCount > a_indices - nextIndex || !result.slots.contains(part.materialSlotId))
                return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.submesh_range"});
            nextIndex += part.indexCount;
        }
    }
    if (nextVertex != a_vertices || nextIndex != a_indices)
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.incomplete_ranges"});
    return R::success(std::move(result));
}

/// @brief 確定済みの区分と実際の Index 値を照合し、別 Mesh の頂点を参照させない
bool vertices_match_indices(const ModelAsset &a_asset, const MeshData &a_mesh)
{
    for (const auto &mesh : a_asset.meshes)
    {
        const auto firstIndex = mesh.submeshes.front().firstIndex;
        const auto &last = mesh.submeshes.back();
        const auto count = last.firstIndex + last.indexCount - firstIndex;
        const auto isInside = [&](std::uint32_t a_index)
        { return a_index >= mesh.firstVertex && a_index - mesh.firstVertex < mesh.vertexCount; };
        const auto isUint16 = a_mesh.index_format() == MeshIndexFormat::Uint16;
        if (!(isUint16 ? std::ranges::all_of(a_mesh.indices16().subspan(firstIndex, count), isInside) :
                         std::ranges::all_of(a_mesh.indices32().subspan(firstIndex, count), isInside)))
            return false;
    }
    return true;
}

/// @brief Header の可変領域だけを走査し、読み越し時に次のフィールドへ進めない
class MetadataReader final
{
  public:
    /// @brief Asset Data から借りた Metadata を読み取る
    explicit MetadataReader(std::span<const std::byte> a_bytes) noexcept : m_bytes(a_bytes)
    {
    }

    /// @brief 必要な固定長整数が残っている場合だけ進める
    [[nodiscard]] std::optional<std::uint32_t> number() noexcept
    {
        const auto bytes = take(sizeof(std::uint32_t));
        return bytes.empty() ? std::nullopt : std::optional{read_number(bytes, 0)};
    }

    /// @brief 長さに続く文字列の借用 View を範囲検証後に返す
    [[nodiscard]] std::optional<std::string_view> text() noexcept
    {
        const auto length = number();
        if (!length || *length > m_bytes.size() || *length > k_maxNameBytes)
            return std::nullopt;
        if (*length == 0)
            return std::string_view{};
        const auto bytes = take(*length);
        return std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    }

    /// @brief 収まる場合だけ指定 Byte 数の View と残りの位置を更新する
    [[nodiscard]] std::span<const std::byte> take(std::size_t a_count) noexcept
    {
        if (a_count > m_bytes.size())
            return {};
        const auto bytes = m_bytes.first(a_count);
        m_bytes = m_bytes.subspan(a_count);
        return bytes;
    }

    /// @brief 残りから次の範囲の確保が妥当か確認するための Byte 数を返す
    [[nodiscard]] std::size_t remaining() const noexcept
    {
        return m_bytes.size();
    }

  private:
    std::span<const std::byte> m_bytes;
};

/// @brief Skin の各値は既存 Geometry と同じ IEEE 754 Little Endian で保存する
void append_skin_float(std::vector<std::byte> &a_bytes, float a_value)
{
    append_number(a_bytes, std::bit_cast<std::uint32_t>(a_value));
}

/// @brief TRS の Float3／Quaternion を Native の Padding に依存せず書き込む
template<typename T>
void append_skin_value(std::vector<std::byte> &a_bytes, const T &a_value)
{
    append_skin_float(a_bytes, a_value.x);
    append_skin_float(a_bytes, a_value.y);
    append_skin_float(a_bytes, a_value.z);
    if constexpr (std::is_same_v<T, math::floatQuaternion>)
    {
        append_skin_float(a_bytes, a_value.w);
    }
}

/// @brief 直列化前に Skin Payload の総バイト数を求め、Model 既定の容量上限を適用できるようにする
std::uint64_t skin_size(const SkinnedMeshData &a_skin, bool a_hasCurves) noexcept
{
    std::uint64_t bytes = k_skinHeaderBytes + a_skin.vertices.size() * k_skinVertexBytes;
    for (const auto &joint : a_skin.joints)
    {
        bytes += k_skinJointBytes + joint.name.size();
    }
    for (const auto &clip : a_skin.clips)
    {
        bytes += k_skinClipBytes + clip.name.size();
        for (const auto &track : clip.tracks)
        {
            bytes += k_skinTrackBytes + 4 * sizeof(float) * (track.translations.size() + track.scales.size()) +
                     5 * sizeof(float) * track.rotations.size();
            if (a_hasCurves)
            {
                bytes += 3 * sizeof(std::uint32_t) +
                         6 * sizeof(float) * (track.translationCurve.tangents.size() + track.scaleCurve.tangents.size()) +
                         8 * sizeof(float) * track.rotationCurve.tangents.size();
            }
        }
    }
    return bytes;
}

/// @brief 長さは各軌跡に持たせ、空の軌跡から Bind Pose の値を選べるようにする
template<typename T>
void append_skin_keys(std::vector<std::byte> &a_bytes, const std::vector<AnimationKey<T>> &a_keys,
                      const AnimationCurve<T> &a_curve, bool a_hasCurves)
{
    if (a_hasCurves)
    {
        append_number(a_bytes, static_cast<std::uint32_t>(a_curve.interpolation));
    }
    append_number(a_bytes, static_cast<std::uint32_t>(a_keys.size()));
    for (const auto &key : a_keys)
    {
        append_skin_float(a_bytes, key.timeSeconds);
        append_skin_value(a_bytes, key.value);
    }
    for (const auto &pair : a_curve.tangents)
    {
        append_skin_value(a_bytes, pair.incoming);
        append_skin_value(a_bytes, pair.outgoing);
    }
}

/// @brief V5 の並びを維持し、V6 のみ Channel ごとの補間と接線を格納する
void append_skin(std::vector<std::byte> &a_bytes, const SkinnedMeshData &a_skin, bool a_hasCurves)
{
    append_number(a_bytes, static_cast<std::uint32_t>(a_skin.joints.size()));
    append_number(a_bytes, static_cast<std::uint32_t>(a_skin.clips.size()));
    for (const auto &joint : a_skin.joints)
    {
        append_string(a_bytes, joint.name);
        append_number(a_bytes, std::bit_cast<std::uint32_t>(joint.parent));
        append_skin_value(a_bytes, joint.restPose.position);
        append_skin_value(a_bytes, joint.restPose.rotation);
        append_skin_value(a_bytes, joint.restPose.scale);
        for (const auto &row : joint.inverseBind.values)
        {
            for (const auto value : row)
            {
                append_skin_float(a_bytes, value);
            }
        }
    }
    for (const auto &clip : a_skin.clips)
    {
        append_string(a_bytes, clip.name);
        append_skin_float(a_bytes, clip.durationSeconds);
        for (const auto &track : clip.tracks)
        {
            append_skin_keys(a_bytes, track.translations, track.translationCurve, a_hasCurves);
            append_skin_keys(a_bytes, track.rotations, track.rotationCurve, a_hasCurves);
            append_skin_keys(a_bytes, track.scales, track.scaleCurve, a_hasCurves);
        }
    }
    for (const auto &vertex : a_skin.vertices)
    {
        for (const auto joint : vertex.joints)
        {
            append_number(a_bytes, joint, sizeof(std::uint16_t));
        }
        for (const auto weight : vertex.weights)
        {
            append_skin_float(a_bytes, weight);
        }
    }
}

/// @brief 不足した入力をゼロと混同せず、境界内で Float を一つ読む
bool read_skin_float(MetadataReader &a_reader, float &a_value) noexcept
{
    const auto bits = a_reader.number();
    if (!bits)
    {
        return false;
    }
    a_value = std::bit_cast<float>(*bits);
    return true;
}

/// @brief Float3 と Quaternion の永続成分を読む
template<typename T>
bool read_skin_value(MetadataReader &a_reader, T &a_value) noexcept
{
    if (!read_skin_float(a_reader, a_value.x) || !read_skin_float(a_reader, a_value.y) ||
        !read_skin_float(a_reader, a_value.z))
    {
        return false;
    }
    if constexpr (std::is_same_v<T, math::floatQuaternion>)
    {
        return read_skin_float(a_reader, a_value.w);
    }
    return true;
}

/// @brief 読み取れるバイト数で Key Count を先に制限し、切り詰めた Payload から確保しない
template<typename T>
bool read_skin_keys(MetadataReader &a_reader, std::vector<AnimationKey<T>> &a_keys,
                    AnimationCurve<T> &a_curve, bool a_hasCurves)
{
    if (a_hasCurves)
    {
        const auto method = a_reader.number();
        if (!method || *method > static_cast<std::uint32_t>(AnimationInterpolation::CubicSpline))
        {
            return false;
        }
        a_curve.interpolation = static_cast<AnimationInterpolation>(*method);
    }
    const auto count = a_reader.number();
    constexpr auto k_components = std::is_same_v<T, math::floatQuaternion> ? 4u : 3u;
    const bool isCubic = a_curve.interpolation == AnimationInterpolation::CubicSpline;
    const auto keyBytes = (1 + k_components * (isCubic ? 3 : 1)) * sizeof(float);
    if (!count || *count > a_reader.remaining() / keyBytes)
    {
        return false;
    }
    a_keys.resize(*count);
    for (auto &key : a_keys)
    {
        if (!read_skin_float(a_reader, key.timeSeconds) || !read_skin_value(a_reader, key.value))
        {
            return false;
        }
    }
    if (isCubic)
    {
        a_curve.tangents.resize(*count);
        for (auto &pair : a_curve.tangents)
        {
            if (!read_skin_value(a_reader, pair.incoming) || !read_skin_value(a_reader, pair.outgoing))
            {
                return false;
            }
        }
    }
    return a_curve.is_valid(a_keys.size());
}

/// @brief 既知の頂点数を使って V5 / V6 の尾部を切り分け、可変長の骨格を境界内で確保する
Result<std::shared_ptr<const SkinnedMeshData>> read_skin(std::span<const std::byte> a_bytes,
                                                         std::uint32_t a_vertices, bool a_hasCurves)
{
    using R = Result<std::shared_ptr<const SkinnedMeshData>>;
    const auto vertexBytes = std::size_t{a_vertices} * k_skinVertexBytes;
    if (vertexBytes > a_bytes.size())
    {
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_vertices"});
    }
    auto bonesAndClips = a_bytes.first(a_bytes.size() - vertexBytes);
    MetadataReader reader(bonesAndClips);
    const auto jointCount = reader.number();
    const auto clipCount = reader.number();
    if (!jointCount || *jointCount == 0 || *jointCount > detail::k_maxSkinJoints ||
        !clipCount || *clipCount == 0 || *clipCount > detail::k_maxSkinClips ||
        std::uint64_t{*jointCount} * k_skinJointBytes +
            std::uint64_t{*clipCount} * (k_skinClipBytes + *jointCount * k_skinTrackBytes) > reader.remaining())
    {
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_counts"});
    }
    auto skin = std::make_shared<SkinnedMeshData>();
    skin->joints.resize(*jointCount);
    for (auto &joint : skin->joints)
    {
        const auto name = reader.text();
        const auto parent = reader.number();
        if (!name || !parent || !read_skin_value(reader, joint.restPose.position) ||
            !read_skin_value(reader, joint.restPose.rotation) || !read_skin_value(reader, joint.restPose.scale))
        {
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_joint"});
        }
        joint.name = *name;
        joint.parent = std::bit_cast<std::int32_t>(*parent);
        for (auto &row : joint.inverseBind.values)
        {
            for (auto &value : row)
            {
                if (!read_skin_float(reader, value))
                {
                    return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_inverse_bind"});
                }
            }
        }
    }
    skin->clips.resize(*clipCount);
    for (auto &clip : skin->clips)
    {
        const auto name = reader.text();
        if (!name || !read_skin_float(reader, clip.durationSeconds) ||
            *jointCount > reader.remaining() / k_skinTrackBytes)
        {
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_clip"});
        }
        clip.name = *name;
        clip.tracks.resize(*jointCount);
        for (auto &track : clip.tracks)
        {
            if (!read_skin_keys(reader, track.translations, track.translationCurve, a_hasCurves) ||
                !read_skin_keys(reader, track.rotations, track.rotationCurve, a_hasCurves) ||
                !read_skin_keys(reader, track.scales, track.scaleCurve, a_hasCurves))
            {
                return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_keys"});
            }
        }
    }
    if (reader.remaining() != 0)
    {
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.trailing_skin"});
    }
    const auto vertexData = a_bytes.last(vertexBytes);
    std::size_t offset = 0;
    skin->vertices.resize(a_vertices);
    for (auto &vertex : skin->vertices)
    {
        for (auto &joint : vertex.joints)
        {
            joint = static_cast<std::uint16_t>(read_number(vertexData, offset, sizeof(std::uint16_t)));
            offset += sizeof(std::uint16_t);
        }
        for (auto &weight : vertex.weights)
        {
            weight = std::bit_cast<float>(read_number(vertexData, offset));
            offset += sizeof(float);
        }
    }
    return R::success(std::move(skin));
}

/// @brief Slot を先に作り、各 SubMesh の Slot 番号を Model 内で永続する ID に戻す
Result<void> read_metadata(ModelAsset &a_asset, std::span<const std::byte> a_header)
{
    using R = Result<void>;
    MetadataReader reader(a_header.subspan(detail::k_modelV2HeaderSize));
    const auto slotCount = read_number(a_header, k_slotCountOffset);
    const auto meshCount = read_number(a_header, k_meshCountOffset);
    a_asset.materialSlots.reserve(slotCount);
    for (std::uint32_t index = 0; index < slotCount; ++index)
    {
        const auto id = reader.text();
        const auto name = reader.text();
        const auto materialBytes = reader.take(k_idSize);
        if (!id || !is_valid_model_material_slot_id(*id) || !name || materialBytes.empty())
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.slot_data"});
        ModelMaterialSlot slot{std::string(*id), std::string(*name), std::nullopt};
        if (!std::ranges::all_of(materialBytes, [](std::byte a_byte) { return a_byte == std::byte{}; }))
            slot.materialAssetId.emplace(reinterpret_cast<const char *>(materialBytes.data()), k_idSize);
        a_asset.materialSlots.push_back(std::move(slot));
    }
    a_asset.meshes.reserve(meshCount);
    for (std::uint32_t index = 0; index < meshCount; ++index)
    {
        const auto name = reader.text();
        const auto firstVertex = reader.number();
        const auto vertexCount = reader.number();
        const auto partCount = reader.number();
        if (!name || !firstVertex || !vertexCount || !partCount || *partCount == 0 ||
            *partCount > reader.remaining() / (3 * sizeof(std::uint32_t)))
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.mesh_data"});
        ModelMesh mesh{std::string(*name), *firstVertex, *vertexCount, {}};
        mesh.submeshes.reserve(*partCount);
        for (std::uint32_t part = 0; part < *partCount; ++part)
        {
            const auto firstIndex = reader.number();
            const auto indexCount = reader.number();
            const auto slotIndex = reader.number();
            if (!firstIndex || !indexCount || !slotIndex || *slotIndex >= a_asset.materialSlots.size())
                return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.submesh_data"});
            mesh.submeshes.push_back({*firstIndex, *indexCount, a_asset.materialSlots[*slotIndex].id});
        }
        a_asset.meshes.push_back(std::move(mesh));
    }
    const auto lodLevelCount = read_number(a_header, k_lodLevelCountOffset);
    const bool hasWeld = has_magic(a_header, k_magicV4);
    for (std::uint32_t index = 0; index < lodLevelCount; ++index)
    {
        const auto distance = reader.number();
        const auto ratio = reader.number();
        const auto weld = hasWeld ? reader.number() : static_cast<std::uint32_t>(ModelLodVertexWeld::ExactAttributes);
        if (!distance || !ratio || !weld || *weld > static_cast<std::uint32_t>(ModelLodVertexWeld::PositionOnly))
        {
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.lod_level_data"});
        }
        a_asset.lodLevels.push_back({std::bit_cast<float>(*distance), std::bit_cast<float>(*ratio),
                                     static_cast<ModelLodVertexWeld>(*weld)});
    }
    // 既定値だけの LOD は V3 を使い、Header と Cook 索引のバージョンを同じ規則で決定する
    if (hasWeld && model_asset_format_version(a_asset) != 4u)
    {
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.lod_level_version"});
    }
    if (reader.remaining() != 0)
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.trailing_metadata"});
    return R::success();
}

/// @brief 同じ Handle の Cursor から必要な Header 範囲だけを読み切る
Result<void> read_header_bytes(IFile &a_file, std::span<std::byte> a_target)
{
    using R = Result<void>;
    while (!a_target.empty())
    {
        const auto read = a_file.read(a_target);
        if (!read.has_value())
            return R::failure(*read.try_error());
        if (*read.try_value() == 0 || *read.try_value() > a_target.size())
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.truncated_header"});
        a_target = a_target.subspan(*read.try_value());
    }
    return R::success();
}
} // namespace

bool is_valid_model_lod_levels(std::span<const ModelLodLevel> a_levels) noexcept
{
    if (a_levels.size() > k_maxModelLodLevels)
    {
        return false;
    }
    float previousDistance = 0.0f;
    float previousRatio = 1.0f;
    for (const auto &level : a_levels)
    {
        if (!std::isfinite(level.switchDistanceMeters) || level.switchDistanceMeters <= previousDistance ||
            !std::isfinite(level.triangleRatio) || level.triangleRatio <= 0.0f || level.triangleRatio >= previousRatio ||
            level.vertexWeld > ModelLodVertexWeld::PositionOnly)
        {
            return false;
        }
        previousDistance = level.switchDistanceMeters;
        previousRatio = level.triangleRatio;
    }
    return true;
}

namespace detail
{
Result<std::size_t> model_header_size(std::span<const std::byte> a_prefix, std::uint64_t a_fileSize)
{
    using R = Result<std::size_t>;
    const bool hasMetadata = has_metadata(a_prefix);
    const auto fixedSize = hasMetadata ? k_modelV2HeaderSize : k_modelHeaderSize;
    if (a_prefix.size() < fixedSize || a_fileSize > k_maxModelSize ||
        (!hasMetadata && !has_magic(a_prefix, k_magicV1)))
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.header"});

    const std::string_view assetId(reinterpret_cast<const char *>(a_prefix.data() + k_modelIdOffset), k_idSize);
    const std::string_view materialId(reinterpret_cast<const char *>(a_prefix.data() + k_materialIdOffset), k_idSize);
    const bool hasMaterial = !std::ranges::all_of(materialId, [](char a_char) { return a_char == '\0'; });
    const auto vertices = read_number(a_prefix, k_vertexCountOffset);
    const auto indices = read_number(a_prefix, k_indexCountOffset);
    const auto attributes = read_number(a_prefix, k_attributesOffset);
    const auto indexWidth = read_number(a_prefix, k_indexWidthOffset);
    if (!is_valid_uuid_text(assetId) ||
        (hasMaterial && (hasMetadata || !is_valid_uuid_text(materialId) || materialId == assetId)) ||
        vertices == 0 || indices == 0 || indices % 3 != 0 || (attributes & ~(k_normal | k_uv0)) != 0 ||
        (indexWidth != 2 && indexWidth != 4))
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.layout"});
    const auto metadataSize = hasMetadata ? read_number(a_prefix, k_metadataSizeOffset) : 0u;
    if (hasMetadata)
    {
        const auto meshes = read_number(a_prefix, k_meshCountOffset);
        const auto slots = read_number(a_prefix, k_slotCountOffset);
        const auto lodLevels = read_number(a_prefix, k_lodLevelCountOffset);
        const bool hasWeld = has_magic(a_prefix, k_magicV4);
        const bool expectsLod = hasWeld || has_magic(a_prefix, k_magicV3);
        const auto levelBytes = hasWeld ? k_lodLevelWithWeldBytes : k_lodLevelBytes;
        // 小さい不正 Header から大量に確保しない。各 Mesh は最低で一つの SubMesh を持つ
        const auto minMetadata = 28ull * meshes + 44ull * slots + std::uint64_t{lodLevels} * levelBytes;
        if (meshes == 0 || meshes > k_maxParts || meshes > vertices || meshes > indices / 3 ||
            slots == 0 || slots > k_maxModelMaterialSlots || metadataSize > k_maxMetadataSize ||
            metadataSize < minMetadata ||
            expectsLod != (lodLevels != 0) || lodLevels > k_maxModelLodLevels)
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.metadata_size"});
    }
    const auto geometryEnd = fixedSize + metadataSize + geometry_size(vertices, indices, attributes, indexWidth);
    if (has_magic(a_prefix, k_magicV5) || has_magic(a_prefix, k_magicV6))
    {
        const auto minSkin = k_skinHeaderBytes + k_skinJointBytes + k_skinClipBytes + k_skinTrackBytes +
                             std::uint64_t{vertices} * k_skinVertexBytes;
        if (geometryEnd > a_fileSize || minSkin > a_fileSize - geometryEnd)
        {
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_size"});
        }
    }
    else if (a_fileSize != geometryEnd)
    {
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.layout"});
    }
    return R::success(fixedSize + metadataSize);
}

Result<ModelAsset> decode_model_header(std::span<const std::byte> a_header, std::uint64_t a_fileSize, Path a_source)
{
    using R = Result<ModelAsset>;
    const auto headerSize = model_header_size(a_header, a_fileSize);
    if (!headerSize.has_value())
        return R::failure(*headerSize.try_error());
    if (a_header.size() < *headerSize.try_value())
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.truncated_header"});
    try
    {
        const std::string_view assetId(reinterpret_cast<const char *>(a_header.data() + k_modelIdOffset), k_idSize);
        ModelAsset asset{std::string(assetId), std::move(a_source), std::nullopt, {}, {}};
        asset.hasAnimationCurves = has_magic(a_header, k_magicV6);
        asset.isSkinned = asset.hasAnimationCurves || has_magic(a_header, k_magicV5);
        if (has_metadata(a_header))
        {
            const auto parsed = read_metadata(asset, a_header.first(*headerSize.try_value()));
            if (!parsed.has_value())
                return R::failure(*parsed.try_error());
            const auto metadata = validate_metadata(asset, read_number(a_header, k_vertexCountOffset),
                                                    read_number(a_header, k_indexCountOffset));
            if (!metadata.has_value())
                return R::failure(*metadata.try_error());
        }
        else if (a_header[k_materialIdOffset] != std::byte{})
        {
            asset.materialAssetId.emplace(reinterpret_cast<const char *>(a_header.data() + k_materialIdOffset),
                                          k_idSize);
        }
        return R::success(std::move(asset));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "ModelAsset.allocation"});
    }
}

Result<ModelAsset> read_model_header(IFileSystem &a_files, const Path &a_source)
{
    auto header = read_model_asset_header(a_files, a_source);
    return header.has_value() ? Result<ModelAsset>::success(std::move(header.try_value()->asset)) :
                                Result<ModelAsset>::failure(*header.try_error());
}

std::vector<std::string_view> model_material_ids(const ModelAsset &a_asset)
{
    if (a_asset.materialAssetId)
        return {*a_asset.materialAssetId};
    std::vector<std::string_view> result;
    result.reserve(a_asset.materialSlots.size());
    for (const auto &slot : a_asset.materialSlots)
    {
        if (slot.materialAssetId)
            result.emplace_back(*slot.materialAssetId);
    }
    std::ranges::sort(result);
    const auto duplicates = std::ranges::unique(result);
    result.erase(duplicates.begin(), duplicates.end());
    return result;
}
} // namespace detail

Result<ModelAssetHeader> read_model_asset_header(IFileSystem &a_files, const Path &a_source, bool a_readClipCount)
{
    using R = Result<ModelAssetHeader>;
    try
    {
        auto opened = a_files.open(a_source);
        if (!opened.has_value())
            return R::failure(*opened.try_error());
        auto file = opened.take_value();
        const auto length = file->size();
        if (!length.has_value())
            return R::failure(*length.try_error());
        const auto fileSize = *length.try_value();
        std::array<std::byte, detail::k_modelV2HeaderSize> prefix{};
        std::span prefixBytes(prefix);
        const auto base = read_header_bytes(*file, prefixBytes.first(detail::k_modelHeaderSize));
        if (!base.has_value())
            return R::failure(*base.try_error());

        const bool hasMetadata = has_metadata(prefixBytes);
        const auto fixedSize = hasMetadata ? detail::k_modelV2HeaderSize : detail::k_modelHeaderSize;
        if (hasMetadata)
        {
            const auto extension = read_header_bytes(*file, prefixBytes.subspan(detail::k_modelHeaderSize));
            if (!extension.has_value())
                return R::failure(*extension.try_error());
        }
        const auto headerSize = detail::model_header_size(prefixBytes.first(fixedSize), fileSize);
        if (!headerSize.has_value())
            return R::failure(*headerSize.try_error());
        std::vector<std::byte> bytes(*headerSize.try_value());
        std::ranges::copy(prefixBytes.first(fixedSize), bytes.begin());
        const auto extra = read_header_bytes(*file, std::span(bytes).subspan(fixedSize));
        if (!extra.has_value())
            return R::failure(*extra.try_error());
        auto asset = detail::decode_model_header(bytes, fileSize, a_source);
        if (!asset.has_value())
            return R::failure(*asset.try_error());
        const auto version = model_asset_format_version(*asset.try_value());
        // Cook の参照検証では頂点列を読み込まず、同じ File から Skin 先頭の個数だけを得る
        std::uint32_t clipCount = 0;
        if (a_readClipCount && asset.try_value()->isSkinned)
        {
            const auto start = bytes.size() + geometry_size(read_number(bytes, k_vertexCountOffset),
                                                            read_number(bytes, k_indexCountOffset),
                                                            read_number(bytes, k_attributesOffset),
                                                            read_number(bytes, k_indexWidthOffset));
            const auto seek = file->seek(static_cast<std::int64_t>(start), SeekOrigin::Begin);
            if (!seek.has_value())
            {
                return R::failure(*seek.try_error());
            }
            std::array<std::byte, k_skinHeaderBytes> counts{};
            const auto read = read_header_bytes(*file, counts);
            if (!read.has_value())
            {
                return R::failure(*read.try_error());
            }
            const auto jointCount = read_number(counts, 0);
            clipCount = read_number(counts, sizeof(std::uint32_t));
            if (jointCount == 0 || jointCount > detail::k_maxSkinJoints ||
                clipCount == 0 || clipCount > detail::k_maxSkinClips)
            {
                return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_counts"});
            }
        }
        return R::success({asset.take_value(), std::move(bytes), fileSize, version, clipCount});
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "ModelAsset.allocation"});
    }
}

Result<std::vector<std::byte>> encode_model_asset(std::string_view a_assetId,
                                                  std::optional<std::string_view> a_materialAssetId,
                                                  const MeshData &a_mesh)
{
    using R = Result<std::vector<std::byte>>;
    if (a_mesh.skin())
    {
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_metadata_required"});
    }
    if (!is_valid_uuid_text(a_assetId) ||
        (a_materialAssetId && (!is_valid_uuid_text(*a_materialAssetId) || *a_materialAssetId == a_assetId)))
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.id"});

    const auto vertices = static_cast<std::uint32_t>(a_mesh.positions().size());
    const auto indices = a_mesh.index_count();
    const auto attributes = (a_mesh.normals().empty() ? 0u : k_normal) | (a_mesh.uv0().empty() ? 0u : k_uv0);
    const auto indexWidth = a_mesh.index_format() == MeshIndexFormat::Uint16 ? 2u : 4u;
    const auto size = detail::k_modelHeaderSize + geometry_size(vertices, indices, attributes, indexWidth);
    if (!vertices || !indices || size > detail::k_maxModelSize)
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.size"});

    try
    {
        std::vector<std::byte> bytes;
        bytes.reserve(static_cast<std::size_t>(size));
        append_text(bytes, k_magicV1);
        append_text(bytes, a_assetId);
        if (a_materialAssetId)
            append_text(bytes, *a_materialAssetId);
        else
            bytes.resize(k_materialIdOffset + k_idSize);
        append_number(bytes, vertices);
        append_number(bytes, indices);
        append_number(bytes, attributes);
        append_number(bytes, indexWidth);
        append_geometry(bytes, a_mesh);
        return R::success(std::move(bytes));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "ModelAsset.allocation"});
    }
}

Result<std::vector<std::byte>> encode_model_asset(const ModelAsset &a_asset, const MeshData &a_mesh)
{
    using R = Result<std::vector<std::byte>>;
    if (!is_valid_uuid_text(a_asset.assetId))
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.id"});
    if ((a_mesh.skin() && !a_asset.lodLevels.empty()) || (a_asset.isSkinned && !a_mesh.skin()))
    {
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.skin_metadata"});
    }
    const auto vertices = static_cast<std::uint32_t>(a_mesh.positions().size());
    const auto indices = a_mesh.index_count();
    const auto attributes = (a_mesh.normals().empty() ? 0u : k_normal) | (a_mesh.uv0().empty() ? 0u : k_uv0);
    const auto indexWidth = a_mesh.index_format() == MeshIndexFormat::Uint16 ? 2u : 4u;
    const auto baseSize = detail::k_modelV2HeaderSize + geometry_size(vertices, indices, attributes, indexWidth);
    if (!vertices || !indices || baseSize > detail::k_maxModelSize)
        return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.size"});
    try
    {
        const auto metadata = validate_metadata(a_asset, vertices, indices);
        if (!metadata.has_value())
            return R::failure(*metadata.try_error());
        // Linear 専用の既存 Model は V5 のまま再出力できる
        const bool hasCurves = a_mesh.skin() && (a_asset.hasAnimationCurves ||
            std::ranges::any_of(a_mesh.skin()->clips, [](const AnimationClipDesc &a_clip)
            {
                return std::ranges::any_of(a_clip.tracks, &AnimationTrackDesc::has_custom_curve);
            }));
        const auto size = baseSize + metadata.try_value()->byteCount +
                          (a_mesh.skin() ? skin_size(*a_mesh.skin(), hasCurves) : 0);
        if (size > detail::k_maxModelSize)
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.size"});
        if (!vertices_match_indices(a_asset, a_mesh))
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.cross_mesh_index"});

        std::vector<std::byte> bytes;
        bytes.reserve(static_cast<std::size_t>(size));
        const bool hasWeld = model_asset_format_version(a_asset) == 4u;
        const auto magic = a_mesh.skin() ? (hasCurves ? k_magicV6 : k_magicV5) : hasWeld ? k_magicV4 :
            a_asset.lodLevels.empty() ? k_magicV2 : k_magicV3;
        append_text(bytes, magic);
        append_text(bytes, a_asset.assetId);
        bytes.resize(k_materialIdOffset + k_idSize);
        append_number(bytes, vertices);
        append_number(bytes, indices);
        append_number(bytes, attributes);
        append_number(bytes, indexWidth);
        append_number(bytes, static_cast<std::uint32_t>(metadata.try_value()->byteCount));
        append_number(bytes, static_cast<std::uint32_t>(a_asset.meshes.size()));
        append_number(bytes, static_cast<std::uint32_t>(a_asset.materialSlots.size()));
        append_number(bytes, static_cast<std::uint32_t>(a_asset.lodLevels.size()));
        for (const auto &slot : a_asset.materialSlots)
        {
            append_string(bytes, slot.id);
            append_string(bytes, slot.name);
            if (slot.materialAssetId)
                append_text(bytes, *slot.materialAssetId);
            else
                bytes.resize(bytes.size() + k_idSize);
        }
        for (const auto &mesh : a_asset.meshes)
        {
            append_string(bytes, mesh.name);
            append_number(bytes, mesh.firstVertex);
            append_number(bytes, mesh.vertexCount);
            append_number(bytes, static_cast<std::uint32_t>(mesh.submeshes.size()));
            for (const auto &part : mesh.submeshes)
            {
                append_number(bytes, part.firstIndex);
                append_number(bytes, part.indexCount);
                append_number(bytes, metadata.try_value()->slots.at(part.materialSlotId));
            }
        }
        for (const auto &level : a_asset.lodLevels)
        {
            append_number(bytes, std::bit_cast<std::uint32_t>(level.switchDistanceMeters));
            append_number(bytes, std::bit_cast<std::uint32_t>(level.triangleRatio));
            if (hasWeld)
            {
                append_number(bytes, static_cast<std::uint32_t>(level.vertexWeld));
            }
        }
        append_geometry(bytes, a_mesh);
        if (a_mesh.skin())
        {
            append_skin(bytes, *a_mesh.skin(), hasCurves);
        }
        return R::success(std::move(bytes));
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "ModelAsset.allocation"});
    }
}

Result<ModelData> decode_model_asset(std::span<const std::byte> a_bytes, Path a_source)
{
    using R = Result<ModelData>;
    auto asset = detail::decode_model_header(a_bytes, a_bytes.size(), std::move(a_source));
    if (!asset.has_value())
        return R::failure(*asset.try_error());
    try
    {
        const auto vertices = read_number(a_bytes, k_vertexCountOffset);
        const auto indices = read_number(a_bytes, k_indexCountOffset);
        const auto attributes = read_number(a_bytes, k_attributesOffset);
        const auto indexWidth = read_number(a_bytes, k_indexWidthOffset);
        std::size_t offset = asset.try_value()->meshes.empty() ? detail::k_modelHeaderSize :
            detail::k_modelV2HeaderSize + read_number(a_bytes, k_metadataSizeOffset);
        const auto takeFloat = [&]
        {
            const auto value = read_number(a_bytes, offset);
            offset += 4;
            return std::bit_cast<float>(value);
        };
        const auto readVectors = [&](std::vector<math::float3> &a_values)
        {
            a_values.resize(vertices);
            for (auto &value : a_values)
                value = {takeFloat(), takeFloat(), takeFloat()};
        };
        MeshDescriptor descriptor;
        readVectors(descriptor.positions);
        if ((attributes & k_normal) != 0)
            readVectors(descriptor.normals);
        if ((attributes & k_uv0) != 0)
        {
            descriptor.uv0.resize(vertices);
            for (auto &value : descriptor.uv0)
                value = {takeFloat(), takeFloat()};
        }
        if (indexWidth == 4)
            descriptor.indices.emplace<std::vector<std::uint32_t>>();
        std::visit([&](auto &a_values)
        {
            a_values.resize(indices);
            for (auto &value : a_values)
            {
                value = static_cast<std::remove_reference_t<decltype(value)>>(read_number(a_bytes, offset, indexWidth));
                offset += indexWidth;
            }
        }, descriptor.indices);
        if (asset.try_value()->isSkinned)
        {
            auto skin = read_skin(a_bytes.subspan(offset), vertices, asset.try_value()->hasAnimationCurves);
            if (!skin.has_value())
            {
                return R::failure(*skin.try_error());
            }
            descriptor.skin = skin.take_value();
        }
        auto mesh = MeshData::create(std::move(descriptor));
        if (!mesh.has_value())
            return R::failure(*mesh.try_error());
        if (!vertices_match_indices(*asset.try_value(), *mesh.try_value()))
            return R::failure({ErrorCategory::InvalidArgument, "ModelAsset.cross_mesh_index"});
        return R::success({asset.take_value(), mesh.take_value()});
    }
    catch (const std::bad_alloc &)
    {
        return R::failure({ErrorCategory::PlatformFailure, "ModelAsset.allocation"});
    }
}

Result<ModelData> read_model_asset(IFileSystem &a_files, const Path &a_source)
{
    try
    {
        auto bytes = a_files.read_all(a_source, detail::k_maxModelSize);
        return bytes.has_value() ? decode_model_asset(*bytes.try_value(), a_source)
                                 : Result<ModelData>::failure(*bytes.try_error());
    }
    catch (const std::bad_alloc &)
    {
        return Result<ModelData>::failure({ErrorCategory::PlatformFailure, "ModelAsset.allocation"});
    }
}
} // namespace cue

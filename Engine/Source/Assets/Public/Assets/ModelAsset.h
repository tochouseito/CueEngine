#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Assets/MeshData.h>
#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <Foundation/Uuid.h>

namespace cue
{
class IFileSystem;

inline constexpr std::size_t k_maxModelMaterialSlots = 1024;

/// @brief Model の永続 Slot は UUID と、既定 Slot 用に予約した文字列を許す
[[nodiscard]] inline bool is_valid_model_material_slot_id(std::string_view a_id) noexcept
{
    return a_id == "default" || is_valid_uuid_text(a_id);
}

/// @brief Model 全体の Index 列にある描画範囲と Material Slot の参照
struct ModelSubMesh final
{
    std::uint32_t firstIndex = 0;
    std::uint32_t indexCount = 0;
    std::string materialSlotId;

    /// @brief 同じ Index 範囲と Slot の関連付けか比較する
    [[nodiscard]] bool operator==(const ModelSubMesh &) const = default;
};

/// @brief Model 全体の頂点列にある Mesh 範囲と、この範囲を使う SubMesh
struct ModelMesh final
{
    std::string name;
    std::uint32_t firstVertex = 0;
    std::uint32_t vertexCount = 0;
    std::vector<ModelSubMesh> submeshes;

    /// @brief 名前・頂点範囲・SubMesh の変更を検出する
    [[nodiscard]] bool operator==(const ModelMesh &) const = default;
};

/// @brief Model 内の永続 Slot と、割り当てた既定 Material の永続 ID
struct ModelMaterialSlot final
{
    std::string id;
    std::string name;
    std::optional<std::string> materialAssetId;

    /// @brief Slot の ID・表示名・既定 Material の変更を検出する
    [[nodiscard]] bool operator==(const ModelMaterialSlot &) const = default;
};

/// @brief 静的 Model の永続 ID と、Geometry の区分・既定 Material を保持する
/// V1 は materialAssetId を利用する。V2 の既定 Material は各 Slot が保持する
struct ModelAsset final
{
    std::string assetId;
    Path source;
    std::optional<std::string> materialAssetId;
    std::vector<ModelMesh> meshes;
    std::vector<ModelMaterialSlot> materialSlots;
};

/// @brief 全 Mesh が共有する Geometry の所有値。Index 値は Model 全体の頂点列を指す
struct ModelData final
{
    ModelAsset asset;
    MeshData mesh;
};

/// @brief 同じ File Handle から検証した Model の索引情報と、Geometry より前の全バイト
struct ModelAssetHeader final
{
    ModelAsset asset;
    std::vector<std::byte> bytes;
    std::uint64_t fileSize = 0;
    std::uint32_t formatVersion = 0;
};

/// @brief 検証済み Mesh と永続 ID を Model File のバイト列に変換する
[[nodiscard]] Result<std::vector<std::byte>> encode_model_asset(std::string_view a_assetId,
                                                               std::optional<std::string_view> a_materialAssetId,
                                                               const MeshData &a_mesh);

/// @brief 全 Mesh・SubMesh・Slot の範囲と参照を検証し、V2 の Model を生成する
[[nodiscard]] Result<std::vector<std::byte>> encode_model_asset(const ModelAsset &a_asset, const MeshData &a_mesh);

/// @brief Model File の Layout と全 Geometry を検証し、入力から独立した所有値を返す
[[nodiscard]] Result<ModelData> decode_model_asset(std::span<const std::byte> a_bytes, Path a_source = {});

/// @brief Content 内の変換済み Model File から CPU Geometry を取得する
[[nodiscard]] Result<ModelData> read_model_asset(IFileSystem &a_files, const Path &a_source);

/// @brief Geometry を読み込まずに、Cook が同じ File の内容を照合できる Header を確認する
[[nodiscard]] Result<ModelAssetHeader> read_model_asset_header(IFileSystem &a_files, const Path &a_source);
} // namespace cue

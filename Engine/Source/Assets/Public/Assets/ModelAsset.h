#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Assets/AssetIdentifiers.h>
#include <Assets/MeshData.h>
#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <Foundation/Uuid.h>

namespace cue
{
class IFileSystem;

inline constexpr std::size_t k_maxModelLodLevels = 4;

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

/// @brief LOD 区画内で、頂点を一つにまとめるときに照合する属性
enum class ModelLodVertexWeld : std::uint8_t
{
    None = 0,
    ExactAttributes = 1,
    PositionOnly = 2,
};

/// @brief 元の描画から一段切り替える距離と、三角形の残存割合・頂点の統合方法
struct ModelLodLevel final
{
    float switchDistanceMeters = 0.0f;
    float triangleRatio = 1.0f;
    ModelLodVertexWeld vertexWeld = ModelLodVertexWeld::ExactAttributes;

    /// @brief 同じ距離・割合・統合方法を保持しているか比較する
    [[nodiscard]] bool operator==(const ModelLodLevel &) const noexcept = default;
};

/// @brief 空は自動 LOD。明示した段は有限の昇順距離と、0〜1 の開区間の降順比率を要求する
[[nodiscard]] bool is_valid_model_lod_levels(std::span<const ModelLodLevel> a_levels) noexcept;

/// @brief 静的 Model の永続 ID と、Geometry の区分・既定 Material・LOD 設定を保持する
/// V1 は materialAssetId を利用する。V2 以降の既定 Material は各 Slot が保持する
struct ModelAsset final
{
    std::string assetId;
    Path source;
    std::optional<std::string> materialAssetId;
    std::vector<ModelMesh> meshes;
    std::vector<ModelMaterialSlot> materialSlots;
    std::vector<ModelLodLevel> lodLevels;
    bool isSkinned = false;
    bool hasAnimationCurves = false;
};

/// @brief Model の保存項目に対応するバージョンを返す。検証済みの Model を受け取る
[[nodiscard]] inline std::uint32_t model_asset_format_version(const ModelAsset &a_asset) noexcept
{
    if (a_asset.isSkinned)
    {
        return a_asset.hasAnimationCurves ? 6u : 5u;
    }
    for (const auto &level : a_asset.lodLevels)
    {
        if (level.vertexWeld != ModelLodVertexWeld::ExactAttributes)
        {
            return 4u;
        }
    }
    return !a_asset.lodLevels.empty() ? 3u : a_asset.meshes.empty() ? 1u : 2u;
}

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
    // Cook で追加照会した Skin ヘッダーの Clip 数。静的 Model または未照会なら 0
    std::uint32_t clipCount = 0;
};

/// @brief 検証済み Mesh と永続 ID を Model File のバイト列に変換する
[[nodiscard]] Result<std::vector<std::byte>> encode_model_asset(std::string_view a_assetId,
                                                               std::optional<std::string_view> a_materialAssetId,
                                                               const MeshData &a_mesh);

/// @brief 全 Mesh・SubMesh・Slot の範囲と参照を検証し、変更した LOD 頂点統合方法は V4 へ保存する
[[nodiscard]] Result<std::vector<std::byte>> encode_model_asset(const ModelAsset &a_asset, const MeshData &a_mesh);

/// @brief Model File の Layout と全 Geometry を検証し、入力から独立した所有値を返す
[[nodiscard]] Result<ModelData> decode_model_asset(std::span<const std::byte> a_bytes, Path a_source = {});

/// @brief Content 内の変換済み Model File から CPU Geometry を取得する
[[nodiscard]] Result<ModelData> read_model_asset(IFileSystem &a_files, const Path &a_source);

/// @brief Geometry を読み込まずに、Cook が同じ File の内容を照合できる Header を確認する
[[nodiscard]] Result<ModelAssetHeader> read_model_asset_header(IFileSystem &a_files, const Path &a_source,
                                                               bool a_readClipCount = false);

/// @brief Content 内の Model の LOD 設定だけを更新し、完全な File を原子的に公開する
/// 同じ Asset を編集する呼出しは呼出側で直列化する
[[nodiscard]] Result<void> set_model_lod_levels(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                               std::span<const ModelLodLevel> a_levels);
} // namespace cue

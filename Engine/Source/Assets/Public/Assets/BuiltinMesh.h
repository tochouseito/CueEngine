#pragma once

#include <string_view>

#include <Assets/MeshData.h>
#include <Foundation/BuiltinAssetId.h>
#include <Foundation/Uuid.h>

namespace cue
{
/// @brief 組み込み Mesh と Project で付与する永続 UUID の表記を検証する
[[nodiscard]] inline bool is_valid_mesh_asset_id(std::string_view a_assetId) noexcept
{
    return is_builtin_mesh_id(a_assetId) || is_valid_uuid_text(a_assetId);
}

/// @brief 原点中心・一辺 1 の Cube を生成する。面ごとの Normal / UV 用に 24 頂点、外向き CCW を使う
/// 各呼出しは独立した CPU Geometry を所有し、GPU や可変 Global Cache を利用しない
[[nodiscard]] Result<MeshData> create_cube_mesh();

/// @brief 衝突・描画・AssetPack で共通の組み込み形状を永続 ID から生成する
[[nodiscard]] Result<MeshData> create_builtin_mesh(std::string_view a_assetId);
} // namespace cue

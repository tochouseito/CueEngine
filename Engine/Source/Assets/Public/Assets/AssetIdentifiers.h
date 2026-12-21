#pragma once

#include <cstddef>
#include <string_view>

#include <Foundation/BuiltinAssetId.h>
#include <Foundation/Uuid.h>

namespace cue
{
/// @brief 同じ永続 ID をプロジェクト索引と製品パック索引に使う
[[nodiscard]] inline bool is_valid_asset_id(std::string_view a_text) noexcept
{
    return is_valid_uuid_text(a_text);
}

/// @brief 組み込み Mesh と Project で付与する永続 UUID の表記を検証する
[[nodiscard]] inline bool is_valid_mesh_asset_id(std::string_view a_assetId) noexcept
{
    return is_builtin_mesh_id(a_assetId) || is_valid_uuid_text(a_assetId);
}

/// @brief Model の永続 Slot は UUID と、既定 Slot 用に予約した文字列を許す
[[nodiscard]] inline bool is_valid_model_material_slot_id(std::string_view a_id) noexcept
{
    return a_id == "default" || is_valid_uuid_text(a_id);
}

inline constexpr std::size_t k_maxModelMaterialSlots = 1024;
} // namespace cue

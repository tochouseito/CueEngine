#pragma once

#include <string_view>

#include <Assets/AssetCatalog.h>

namespace cue
{
/// @brief Editor のパノラマ取り込みが扱う PNG・JPEG・Radiance HDR 拡張子を判定する
[[nodiscard]] bool is_panorama_source(const Path &a_source);

/// @brief Content 内のパノラマから Cubemap DDS と隣接メタデータを新規登録する
/// 生成済みの同名ファイルは保護し、登録に失敗した場合は今回の DDS を回収する
[[nodiscard]] Result<TextureAsset> import_panorama_cubemap(IFileSystem &a_files, const Path &a_contentRoot,
                                                           const Path &a_source, std::string_view a_assetId);
} // namespace cue

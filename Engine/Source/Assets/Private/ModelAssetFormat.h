#pragma once

#include <cstddef>
#include <cstdint>

#include <Assets/ModelAsset.h>

namespace cue::detail
{
inline constexpr std::size_t k_modelHeaderSize = 96;
inline constexpr std::size_t k_modelV2HeaderSize = 112;
inline constexpr std::size_t k_maxModelSize = 64 * 1024 * 1024;

/// @brief 固定部から Geometry が始まる位置を検証する。V2 以降は拡張固定部までを渡す
[[nodiscard]] Result<std::size_t> model_header_size(std::span<const std::byte> a_prefix, std::uint64_t a_fileSize);

/// @brief 索引に必要な ID と Geometry の範囲を、可変部を含む Header から検証する
[[nodiscard]] Result<ModelAsset> decode_model_header(std::span<const std::byte> a_header, std::uint64_t a_fileSize,
                                                    Path a_source = {});

/// @brief Content 走査時に Model File の Header だけを読む
[[nodiscard]] Result<ModelAsset> read_model_header(IFileSystem &a_files, const Path &a_source);

/// @brief 旧形式と Slot 形式の既定 Material を重複なしの ID 順に借用する
/// 返した View は a_asset の破棄・移動・変更まで有効
[[nodiscard]] std::vector<std::string_view> model_material_ids(const ModelAsset &a_asset);
} // namespace cue::detail

#pragma once

#include <span>

#include <Assets/AssetCatalog.h>

namespace cue::detail
{
/// @brief WIC の PNG・JPEG Decoder を使い、Editor のパノラマを sRGB の RGBA8 に展開する
[[nodiscard]] Result<TextureData> decode_panorama_ldr(const TextureAsset &a_asset, std::span<std::byte> a_bytes,
                                                      bool a_isJpeg);
} // namespace cue::detail

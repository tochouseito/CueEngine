#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <Foundation/Result.h>

namespace cue
{
class MemoryBuffer;

enum class TextureColorSpace
{
    Srgb,
    Linear
};

/// @brief CPU から GPU へ渡す Texel または Block の形式
enum class TextureFormat
{
    Rgba8,
    Bc1,
    Bc2,
    Bc3,
    Bc4,
    Bc5,
    Bc7,
    Rgba16Float
};

inline constexpr std::uint32_t k_textureDimensionLimit = 16384;
inline constexpr std::uint32_t k_textureMipLimit = 15;
inline constexpr std::uint64_t k_textureDataByteLimit = 256ull * 1024 * 1024;
inline constexpr std::size_t k_ddsHeaderSize = 148;
inline constexpr std::uint64_t k_maxDdsSize = k_ddsHeaderSize + k_textureDataByteLimit;

/// @brief 各面を大きい Mip から並べ、各行を Padding なしで連結した所有値
/// 編集用の bytes と製品 DDS の ddsBytes のどちらかを保持し、複製時は後者の元領域を共有する
struct TextureData final
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    TextureColorSpace colorSpace = TextureColorSpace::Srgb;
    std::vector<std::byte> bytes;
    TextureFormat format = TextureFormat::Rgba8;
    std::uint32_t mipCount = 1;
    // Pack の DDS は Header を含む元の領域を共有し、Mip の再複写を避ける
    std::shared_ptr<const MemoryBuffer> ddsBytes;
    // Cubemap は +X、-X、+Y、-Y、+Z、-Z の順に全 Mip を面単位で格納する
    bool isCube = false;

    /// @brief Vector または DDS の所有領域から全ての面と Mip を借用する。構造変更まで有効
    [[nodiscard]] std::span<const std::byte> mip_bytes() const noexcept;
};

/// @brief Scene と Runtime で同じ Texture の準備結果を共有する
struct TextureResource final
{
    TextureData data;
    std::string assetId;
};

struct TextureMipLayout final
{
    std::uint32_t rowBytes = 0;
    std::uint32_t rowCount = 0;
};

/// @brief 指定した Mip の Texel／Block 行数を求める。範囲外・未知形式は空の Layout を返す
[[nodiscard]] TextureMipLayout texture_mip_layout(TextureFormat a_format, std::uint32_t a_width,
                                                  std::uint32_t a_height, std::uint32_t a_mip) noexcept;

/// @brief 外部入力量を制限し、Mip 連結データが過不足なく収まることを確認する
[[nodiscard]] Result<void> validate_texture_data(const TextureData &a_texture);

/// @brief DDS Header だけで単一 Cubemap の候補を識別する
/// Header は呼出中だけ借用する。本文と形式の完全な検証は Decode が担当する
[[nodiscard]] bool is_cubemap_dds(std::span<const std::byte> a_header) noexcept;
/// @brief 製品向け DX10 Header を持つ DDS を検証し、借用入力から Mip を複写する
[[nodiscard]] Result<TextureData> decode_texture_dds(std::span<const std::byte> a_bytes);
/// @brief 所有済み DDS を検証し、Mip の再複写なしで TextureData へ移す
[[nodiscard]] Result<TextureData> decode_texture_dds(MemoryBuffer a_bytes);
/// @brief Editor 用の DX10／旧形式 DDS を検証し、指定の色空間で圧縮形式と Mip を保持する
/// 入力は呼出中だけ借用し、TextureData は Mip 本文を所有する
[[nodiscard]] Result<TextureData> decode_source_texture_dds(std::span<const std::byte> a_bytes,
                                                            TextureColorSpace a_colorSpace);
/// @brief 検証済みの 2D Texture または Cubemap を、全 Mip とともに DX10 DDS へ書き出す
/// 元の Texture は呼出中だけ借用する。失敗時に部分的な DDS は返さない
[[nodiscard]] Result<std::vector<std::byte>> encode_texture_dds(const TextureData &a_texture);
/// @brief 圧縮形式と Mip 本文を保ち、検証済み Source を製品の DX10 Header に揃える
/// 入力は呼出中だけ借用し、返却値は正規化後の全バイトを所有する
[[nodiscard]] Result<std::vector<std::byte>> cook_source_texture_dds(std::span<const std::byte> a_bytes,
                                                                    TextureColorSpace a_colorSpace);
} // namespace cue

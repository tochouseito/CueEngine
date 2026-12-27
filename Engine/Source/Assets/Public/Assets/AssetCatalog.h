#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <Assets/AssetIdentifiers.h>
#include <Assets/AssetId.h>
#include <Assets/AudioClip.h>
#include <Assets/DataTable.h>
#include <Assets/EffectAsset.h>
#include <Assets/MaterialGraph.h>
#include <Assets/MaterialProperties.h>
#include <Assets/ModelAsset.h>
#include <Assets/TextureData.h>
#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <Foundation/Uuid.h>

namespace cue
{
class IFileSystem;

/// @brief 隣接する .cuemeta から解決した PNG／DDS の所有情報
struct TextureAsset final
{
    std::string assetId;
    Path source;
    TextureColorSpace colorSpace = TextureColorSpace::Srgb;
    // Scene から参照されない場合も、製品 App の実行時読込みに使えるよう Cook の対象に加える
    bool isPackageRequested = false;
    // DDS の Header から得た形状。本文の検証は Resource の読込みで行う
    bool isCube = false;
};

/// @brief .cuesound と元音源の位置、形式、任意のループ範囲を保持する
struct AudioAsset final
{
    std::string assetId;
    Path definition;
    Path source;
    AudioEncoding encoding = AudioEncoding::WavPcm;
    std::uint64_t loopStartFrame = 0;
    std::uint64_t loopEndFrame = 0;
};

/// @brief .cuemat v5 の追加 Map と線形係数。AO と質感 Map は同一の画像を参照できる
struct MaterialSurface final
{
    std::optional<std::string> normalTexture;
    std::optional<std::string> emissiveTexture;
    std::optional<std::string> occlusionTexture;
    SurfaceLayers layers;
    std::optional<std::string> anisotropyTexture;
    std::optional<std::string> coatNormalTexture;
    MaterialGraph graph;

    /// @brief 係数または参照 ID に変更があるかを判定する
    [[nodiscard]] constexpr bool operator==(const MaterialSurface &) const noexcept = default;
};

/// @brief .cuemat の Material 定義と参照テクスチャの永続 ID
struct MaterialAsset final
{
    std::string assetId;
    Path source;
    std::array<float, 4> baseColor{1.0f, 1.0f, 1.0f, 1.0f};
    std::optional<std::string> baseColorTexture;
    std::optional<MetallicRoughness> metallicRoughness;
    std::optional<std::string> metallicRoughnessTexture;
    MaterialAlpha alpha;
    // 再 Import で元の Alpha が変わっても、Inspector で確定した手動設定を優先する
    std::optional<MaterialAlpha> alphaOverride;
    MaterialSurface surface;
};

/// @brief Editor と製品 Runtime が描画へ渡す設定を同じ優先順位で解決する
[[nodiscard]] constexpr MaterialAlpha effective_material_alpha(const MaterialAsset &a_material) noexcept
{
    return a_material.alphaOverride.value_or(a_material.alpha);
}

/// @brief Material 定義の保存版を求め、Pack の索引と本文で同じ値を使う
[[nodiscard]] constexpr std::uint32_t material_asset_format_version(const MaterialAsset &a_material) noexcept
{
    // 拡張値を使わない既存 Material の形式と Asset ID を維持する
    const auto &surface = a_material.surface;
    const auto &layers = surface.layers;
    if (surface.graph != MaterialGraph{})
    {
        return 7u;
    }
    if (surface.anisotropyTexture || surface.coatNormalTexture || layers.anisotropyRotationDegrees != 0 ||
        layers.coatNormalScale != 1 || layers.sheenColor != SurfaceLayers{}.sheenColor || layers.sheenRoughness != 0.5f)
    {
        return 6u;
    }
    if (a_material.surface != MaterialSurface{})
    {
        return 5u;
    }
    if (a_material.alpha != MaterialAlpha{} || a_material.alphaOverride)
    {
        return 4u;
    }
    return a_material.metallicRoughnessTexture ? 3u : (a_material.metallicRoughness ? 2u : 1u);
}

/// @brief UTF-8 の Material v1–v7 を検証して所有値に変換する。Texture の参照整合は索引で検証する
[[nodiscard]] Result<MaterialAsset> parse_material_asset(std::string_view a_text, Path a_source = {});

/// @brief 検証済み Material の所有値を Editor と製品 Pack に共通の UTF-8 表現へ戻す
[[nodiscard]] std::string serialize_material_asset(const MaterialAsset &a_material);

/// @brief Content 内の既存 Folder に白い単色 Material を作成する。既存ファイルと登録済み ID は上書きしない
/// 同じ Content への変更は呼出側で直列化する。作成後の値は呼出側が所有する
[[nodiscard]] Result<MaterialAsset> create_material_asset(IFileSystem &a_files, const Path &a_contentRoot,
                                                         const Path &a_file, std::string_view a_assetId);

/// @brief Catalog に登録済みの Material の色を保存し、ID と Texture 参照を維持する
/// 同じ Content の更新は呼出側で直列化する。失敗時は旧定義を維持する
[[nodiscard]] Result<void> set_material_base_color(IFileSystem &a_files, const Path &a_contentRoot,
                                                   const Path &a_source, const std::array<float, 4> &a_color);

/// @brief Material の金属度と粗さを保存する。未指定で従来の描画方式に戻す
/// 同じ Content の更新は呼出側で直列化する。失敗時は旧定義を維持する
[[nodiscard]] Result<void> set_material_metallic_roughness(IFileSystem &a_files, const Path &a_contentRoot,
                                                          const Path &a_source,
                                                          std::optional<MetallicRoughness> a_values);

/// @brief Asset 編集画面で変更した色と係数を一回の置換で保存し、ID と Texture 参照を維持する
/// 同じ Content の更新は呼出側で直列化する。失敗時は旧定義を維持する
[[nodiscard]] Result<void> set_material_properties(IFileSystem &a_files, const Path &a_contentRoot,
                                                   const Path &a_source, const std::array<float, 4> &a_color,
                                                   std::optional<MetallicRoughness> a_values);

/// @brief 色・係数・リニアの係数 Map を検証し、一回の置換で保存する。Map 未指定で参照を解除する
/// Alpha・表面設定・Base Color Map は呼出中だけ借用する。nullptr は既存の設定を維持する
/// Base Color Map は空の optional で解除し、新しい参照は sRGB の Texture2D に限る
/// 同じ Content の更新は呼出側で直列化する。失敗時は旧定義を維持する
[[nodiscard]] Result<void> set_material_properties(IFileSystem &a_files, const Path &a_contentRoot,
                                                   const Path &a_source, const std::array<float, 4> &a_color,
                                                   std::optional<MetallicRoughness> a_values,
                                                   std::optional<std::string> a_metallicRoughnessTexture,
                                                   const std::optional<MaterialAlpha> *a_alphaOverride = nullptr,
                                                   const MaterialSurface *a_surface = nullptr,
                                                   const std::optional<std::string> *a_baseColorTexture = nullptr);

/// @brief Content 内の Texture／Material／Model を同じ永続 ID 空間で管理する読み取り専用索引
/// 参照・Span は索引の破棄、Move、代入まで借用する。公開後の読み取りは並行実行できる
class AssetCatalog final
{
  public:
    /// @brief 絶対 Content Root を走査し、ID の重複と Material・Model の参照を検証する
    /// 外部 Link をたどらず、FileSystem は呼出中だけ借用する。失敗時に部分索引を公開しない
    [[nodiscard]] static Result<AssetCatalog> load(IFileSystem &a_files, const Path &a_contentRoot);

    /// @brief 期待する種類の Project Asset または組み込み Asset を解決できるか検証する
    [[nodiscard]] Result<void> lookup(const AssetId &a_id) const;

    /// @brief 種類を照合して Texture を借用する。無効 ID・欠落・型違いを区別する
    [[nodiscard]] Result<const TextureAsset *> texture(std::string_view a_assetId) const;
    /// @brief 種類を照合して Material を借用する。無効 ID・欠落・型違いを区別する
    [[nodiscard]] Result<const MaterialAsset *> material(std::string_view a_assetId) const;
    /// @brief 種類を照合して Model を借用する。無効 ID・欠落・型違いを区別する
    [[nodiscard]] Result<const ModelAsset *> model(std::string_view a_assetId) const;
    /// @brief 種類を照合して Audio の定義を借用する
    [[nodiscard]] Result<const AudioAsset *> audio(std::string_view a_assetId) const;
    /// @brief 種類を照合して Effect の定義を借用する
    [[nodiscard]] Result<const EffectAsset *> effect(std::string_view a_assetId) const;
    /// @brief 生の音源全体を読まずに Clip を開く。返却した範囲 Reader は開いた File を所有する
    /// FileSystem は Reader の最後の所有者より長く生存させる。複数の読込 Thread から使用できる
    [[nodiscard]] Result<AudioClip> read_audio(IFileSystem &a_files, std::string_view a_assetId,
                                               std::stop_token a_stop = {}) const;
    /// @brief ID 順の Texture 一覧を借用する
    [[nodiscard]] std::span<const TextureAsset> textures() const noexcept;
    /// @brief ID 順の Material 一覧を借用する
    [[nodiscard]] std::span<const MaterialAsset> materials() const noexcept;
    /// @brief ID 順の Model 一覧を借用する
    [[nodiscard]] std::span<const ModelAsset> models() const noexcept;
    /// @brief ID 順に並んだ最後の有効な Table Import 結果を借用する
    [[nodiscard]] std::span<const DataTableAsset> tables() const noexcept;
    /// @brief ID 順の Audio 定義を借用する
    [[nodiscard]] std::span<const AudioAsset> audio_clips() const noexcept;
    /// @brief ID 順の Effect 定義を借用する
    [[nodiscard]] std::span<const EffectAsset> effects() const noexcept;

  private:
    /// @brief 検証が完了するまで空の索引を外部へ公開しない
    AssetCatalog() = default;

    std::vector<TextureAsset> m_textures;
    std::vector<MaterialAsset> m_materials;
    std::vector<ModelAsset> m_models;
    std::vector<DataTableAsset> m_tables;
    std::vector<AudioAsset> m_audio;
    std::vector<EffectAsset> m_effects;
};

/// @brief Source の拡張子から DDS か判定する。大文字小文字は区別しない
[[nodiscard]] bool is_dds_texture_source(const Path &a_source);

/// @brief Content 内の既存 PNG／DDS を登録する。再 Import では既存 ID と Metadata の設定を再利用する
/// Root と Source は絶対 Path で指定し、FileSystem は呼出中だけ借用する
/// 新規 Metadata は書込み成功後に公開する。既存 Metadata を置換しない
/// 同じ Content の書込み操作は呼出側で直列化する
[[nodiscard]] Result<TextureAsset> import_texture(IFileSystem &a_files, const Path &a_contentRoot,
                                                   const Path &a_source, std::string_view a_assetId,
                                                   TextureColorSpace a_colorSpace = TextureColorSpace::Srgb);

/// @brief 登録済み Texture の色空間を置換する。Material の用途が要求する色空間は維持する
/// 同じ Content の更新は呼出側で直列化する。失敗時は Metadata の設定を維持する
[[nodiscard]] Result<void> set_texture_color_space(IFileSystem &a_files, const Path &a_contentRoot,
                                                   const Path &a_source, TextureColorSpace a_colorSpace);

/// @brief Content 内の WAV または Ogg を .cuesound として登録する。再 Import は既存の定義を返す
/// Root と Source は絶対 Path を指定する。同じ Content 内の更新は呼出側で直列化する
[[nodiscard]] Result<AudioAsset> import_audio(IFileSystem &a_files, const Path &a_contentRoot, const Path &a_source,
                                               std::string_view a_assetId, std::uint64_t a_loopStartFrame = 0,
                                               std::uint64_t a_loopEndFrame = 0);

/// @brief 同じ ID と Source の定義へループ位置を原子的に保存し、更新した所有値を返す
/// 現在の音源実尺を超える場合は保存しない。既に開いた Clip は元のループ範囲を保持する
[[nodiscard]] Result<AudioAsset> set_audio_loop(IFileSystem &a_files, const AudioAsset &a_asset,
                                                std::uint64_t a_loopStartFrame, std::uint64_t a_loopEndFrame);

/// @brief 編集を開いた時点の PCM Frame 数を同期取得する。保存済みのループ範囲を変更しない
[[nodiscard]] Result<std::uint64_t> audio_frame_count(IFileSystem &a_files, const AudioAsset &a_asset);

/// @brief Cook 用に .cuesound と音源の実尺を再検査する。FileSystem は呼出中だけ借用する
[[nodiscard]] Result<void> validate_audio_definition(IFileSystem &a_files, const Path &a_definition);
} // namespace cue

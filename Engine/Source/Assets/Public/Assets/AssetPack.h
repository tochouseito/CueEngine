#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Assets/AssetId.h>
#include <Assets/AudioClip.h>
#include <Assets/DataTable.h>
#include <Assets/PrefabData.h>
#include <Assets/ShaderData.h>
#include <Assets/TextureData.h>
#include <Assets/VideoClip.h>
#include <Foundation/Path.h>
#include <Foundation/Result.h>
#include <Memory/MemoryAllocator.h>
#include <RenderData/SkeletalAnimationData.h>

namespace cue
{
/// @brief 連続する Unicode 符号位置に対応する固定幅の A8 字形。行は上から下の順に並ぶ
struct BitmapFont final
{
    std::uint32_t first = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::byte> coverage;

    /// @brief Font を所有している間だけ有効な字形を返す。範囲外の字形は空
    [[nodiscard]] std::span<const std::byte> glyph(char32_t a_character) const noexcept;
};

class IAsyncFile;
class IFileSystem;
class JobSystem;

inline constexpr std::string_view k_gameAssetPack = "Content/Assets.cuepak";

/// @brief Payload と依存関係を型付き ID から解決する。組み込み Asset の範囲は空
struct AssetPackEntry final
{
    AssetId id;
    std::uint32_t formatVersion;
    std::uint64_t offset;
    std::uint64_t size;
    std::vector<AssetId> dependencies;
};

/// @brief 製品パックの索引と開いた File を所有し、各 Asset の必要な範囲だけ読み込む
/// 借用する FileSystem と Allocator は Pack より長く生存させる。読込中の移動・破棄は呼出側で防ぐ
class AssetPack final
{
  public:
    /// @brief 開いた File とその索引の所有権を移す。移動元の借用は失効する
    AssetPack(AssetPack &&a_other) noexcept;
    /// @brief 旧 File を閉じ、新しい索引と File の所有権を移す
    AssetPack &operator=(AssetPack &&a_other) noexcept;
    /// @brief Pack の借用を失効させ、開いた File を閉じる
    ~AssetPack();

    /// @brief 同期読込用の Allocator を所有し、索引と Material・Model の参照を検証してから公開する
    [[nodiscard]] static Result<AssetPack> open(IFileSystem &a_files, const Path &a_file);
    /// @brief 同期読込の作業領域と read_scene_buffer の本文を、呼出側の予算で管理する
    /// Allocator は Pack の破棄まで借用する
    [[nodiscard]] static Result<AssetPack> open(IFileSystem &a_files, const Path &a_file,
                                                const MemoryAllocator &a_allocator);

    /// @brief バックグラウンド Thread で位置指定 I/O を発行し、索引と参照を検証してから公開する
    /// 呼出 Thread は I/O の完了を待つ。Allocator は Pack より長く生存させる
    /// Stop Token は Open とその後の Payload 読込に共通し、取消時も I/O 完了まで領域を保持する
    [[nodiscard]] static Result<AssetPack> open_async(IFileSystem &a_files, const Path &a_file,
                                                      const MemoryAllocator &a_allocator, std::stop_token a_stop = {});

    /// @brief 起動時は Header と索引だけを読み、各 Payload は ID で要求された時点で検証する
    /// open_async と同じ借用・取消契約を持つ。materials / models の一括メタデータは生成しない
    [[nodiscard]] static Result<AssetPack> open_index_async(IFileSystem &a_files, const Path &a_file,
                                                            const MemoryAllocator &a_allocator,
                                                            std::stop_token a_stop = {});

    /// @brief ID と期待する型を照合し、Pack が生存し移動されるまで索引情報を借用する
    /// CUEPACK1 を索引だけで開いた場合、依存は read_model / read_material から得る
    [[nodiscard]] Result<const AssetPackEntry *> lookup(const AssetId &a_id) const;

    /// @brief Pack が生存し移動するまで Material 定義を借用する
    [[nodiscard]] std::span<const MaterialAsset> materials() const noexcept;
    /// @brief Pack が生存し移動するまで Model の永続 ID と既定 Material を借用する
    [[nodiscard]] std::span<const ModelAsset> models() const noexcept;

    /// @brief 同じ File Handle の読み込み範囲を Asset ID で決め、DDS から Mip Data を取り出す
    [[nodiscard]] Result<TextureData> read_texture(std::string_view a_assetId) const;
    /// @brief 起動時の Token を置き換え、この Texture 要求の取消だけを Native I/O に通知する
    /// JobSystem 指定時は CPU Decode だけを委譲して完了を回収する。呼出 Thread は I/O 待機を許容すること
    [[nodiscard]] Result<TextureData> read_texture(std::string_view a_assetId, std::stop_token a_stop,
                                                  JobSystem *a_cpuJobs = nullptr) const;
    /// @brief 同じ File Handle から指定 Model の Geometry を読み、所有値を返す
    [[nodiscard]] Result<ModelData> read_model(std::string_view a_assetId) const;
    /// @brief 起動時の Token を置き換え、この Model 要求の取消だけを Native I/O に通知する
    /// JobSystem 指定時は CPU Decode だけを委譲して完了を回収する。呼出 Thread は I/O 待機を許容すること
    [[nodiscard]] Result<ModelData> read_model(std::string_view a_assetId, std::stop_token a_stop,
                                               JobSystem *a_cpuJobs = nullptr) const;
    /// @brief Model と同じ ID で骨格と全 Clip を所有し、描画用の頂点バッファは保持しない
    [[nodiscard]] Result<std::shared_ptr<const SkinnedMeshData>> read_skeleton(
        const AssetId &a_id, std::stop_token a_stop = {}) const;
    /// @brief Clip 参照の有効期間中は参照先の骨格も所有する
    [[nodiscard]] Result<std::shared_ptr<const AnimationClipDesc>> read_clip(
        const AssetId &a_id, std::string_view a_name, std::stop_token a_stop = {}) const;
    /// @brief 映像・音声の長さを照合してから、Pack 破棄後も保持できる Clip を返す
    [[nodiscard]] Result<std::shared_ptr<const VideoClip>> read_video(
        const AssetId &a_id, std::stop_token a_stop = {}) const;
    /// @brief 固定幅 Font の字形データを Pack と独立して保持する
    [[nodiscard]] Result<std::shared_ptr<const BitmapFont>> read_font(
        const AssetId &a_id, std::stop_token a_stop = {}) const;
    /// @brief 指定 Material だけを読み、本文の Texture 参照を Pack 内の型と索引で検証する
    [[nodiscard]] Result<MaterialAsset> read_material(std::string_view a_assetId, std::stop_token a_stop) const;
    /// @brief Scene を従来の連続配列で返す。同期時は呼出側に渡す配列へ直接読み込む
    [[nodiscard]] Result<std::vector<std::byte>> read_scene(const AssetId &a_id) const;
    /// @brief 起動時の Token を置き換え、この Scene 要求だけを取消可能にする
    [[nodiscard]] Result<std::vector<std::byte>> read_scene(const AssetId &a_id, std::stop_token a_stop) const;
    /// @brief 読込済み Scene の所有権を移す。返却した本文は Pack や Allocator の破棄後も参照できる
    [[nodiscard]] Result<MemoryBuffer> read_scene_buffer(const AssetId &a_id) const;
    /// @brief 起動時の Token を置き換え、この Scene 要求だけを取消可能にする
    [[nodiscard]] Result<MemoryBuffer> read_scene_buffer(const AssetId &a_id, std::stop_token a_stop) const;
    /// @brief 型付き ID の Prefab 本文を、検証済み索引の依存先とともに取得する
    [[nodiscard]] Result<PrefabResource> read_prefab(const AssetId &a_id, std::stop_token a_stop = {}) const;
    /// @brief 起動時に使う Table を索引順に検証・復元する。借用する Pack と Allocator は完了まで維持する
    [[nodiscard]] Result<std::vector<std::pair<std::string, DataTable>>> read_tables(std::stop_token a_stop) const;
    /// @brief Audio Metadata だけを読み、後続の範囲読込を同じ Pack File に限定する
    /// 返した Reader をすべて破棄するまで Pack、FileSystem と Allocator を生存させ、Pack を移動しない
    [[nodiscard]] Result<AudioClip> read_audio(const AssetId &a_id, std::stop_token a_stop = {}) const;
    /// @brief Emitter の本文と索引を照合して所有値を返す。Texture 本文は依存先 ID から別途取得する
    [[nodiscard]] Result<EffectAsset> read_effect(const AssetId &a_id, std::stop_token a_stop = {}) const;
    /// @brief 製品 Host が Cook 済み Shader を使う版かを判定する。Shader 欠損時も該当する
    [[nodiscard]] bool uses_cooked_shaders() const noexcept;
    /// @brief Cook 済み Shader をすべて検証し、重複のない Key 順の所有値を返す
    [[nodiscard]] Result<std::vector<CookedShader>> read_shaders() const;

  private:
    /// @brief 索引の検証前は Pack を外部に構築させない
    AssetPack();

    struct ReadBuffer;
    struct CursorFile;

    /// @brief 同じ位置指定 Handle を使い、一括メタデータの要否に応じて初期化する
    [[nodiscard]] static Result<AssetPack> open_positioned(IFileSystem &a_files, const Path &a_file,
                                                           const MemoryAllocator &a_allocator, std::stop_token a_stop,
                                                           bool a_loadMetadata);
    /// @brief Pack の索引を検証し、必要な呼出側には一括メタデータも提供する
    [[nodiscard]] static Result<AssetPack> initialize(AssetPack a_pack, std::uint64_t a_fileSize, bool a_loadMetadata);
    /// @brief Payload を読まずに索引の範囲と依存を検証する
    [[nodiscard]] Result<void> load_index(std::uint64_t a_fileSize);
    /// @brief 索引の参照先と照合しながら Material と Model のメタデータを準備する
    [[nodiscard]] Result<void> load_metadata();
    /// @brief 指定 Material 本文を不変の範囲として解析し、索引と同じ ID であることを確認する
    [[nodiscard]] Result<MaterialAsset> read_material_entry(const AssetPackEntry &a_entry, std::stop_token a_stop) const;
    /// @brief 指定範囲全体を所有し、解析が終わるまで元のバイト列を借用できるようにする
    [[nodiscard]] Result<ReadBuffer> read_range(std::uint64_t a_offset, std::size_t a_size,
                                               std::stop_token a_stop) const;
    /// @brief 同期 File の Cursor を保護し、呼出側が所有する範囲に読み込む
    [[nodiscard]] Result<void> read_cursor_range(std::uint64_t a_offset, std::span<std::byte> a_bytes,
                                                std::stop_token a_stop) const;
    /// @brief 既存の配列 API に合わせる。同期時は最終配列へ直接読み込む
    [[nodiscard]] Result<std::vector<std::byte>> read_range_vector(std::uint64_t a_offset, std::size_t a_size,
                                                                  std::stop_token a_stop) const;
    /// @brief Scene 用の従来の診断を保ったまま、二つの所有 API で同じ索引を引く
    [[nodiscard]] Result<const AssetPackEntry *> lookup_scene(const AssetId &a_id) const;

    /// @brief ソート済みの索引を二分探索し、Pack の生存中だけ Entry を借用する
    [[nodiscard]] const AssetPackEntry *find(std::string_view a_assetId) const noexcept;

    std::unique_ptr<MemoryAllocator> m_ownedAllocator;
    std::unique_ptr<CursorFile> m_cursorFile;
    std::unique_ptr<IAsyncFile> m_asyncFile;
    const MemoryAllocator *m_allocator = nullptr;
    std::stop_token m_stop;
    std::vector<AssetPackEntry> m_index;
    std::vector<AssetPackEntry> m_builtinModels;
    std::vector<MaterialAsset> m_materials;
    std::vector<ModelAsset> m_models;
    bool m_hasIndexedDependencies = false;
    bool m_usesCookedShaders = false;
};
} // namespace cue

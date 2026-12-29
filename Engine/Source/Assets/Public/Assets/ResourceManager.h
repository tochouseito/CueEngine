#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Assets/AssetId.h>
#include <Assets/AudioClip.h>
#include <Assets/DataTable.h>
#include <Assets/ModelAsset.h>
#include <Assets/PrefabData.h>
#include <Assets/TextureData.h>
#include <Foundation/Result.h>
#include <Memory/MemoryAllocator.h>

namespace cue
{
class ThreadFactory;
struct ModelResource;

namespace detail
{
struct ResourceRequestRecord;
}
/// @brief 読込済み Material と、参照している Texture の所有値
struct MaterialResource final
{
    MaterialAsset material;
    std::shared_ptr<const TextureResource> texture;
    std::shared_ptr<const TextureResource> metallicRoughnessTexture;
    std::shared_ptr<const TextureResource> normalTexture;
    std::shared_ptr<const TextureResource> emissiveTexture;
    std::shared_ptr<const TextureResource> occlusionTexture;
    std::shared_ptr<const TextureResource> anisotropyTexture;
    std::shared_ptr<const TextureResource> coatNormalTexture;
    // 固定入力の旧材質は命令領域を確保しない
    std::shared_ptr<const MaterialProgram> program;
};

/// @brief Effect と参照先の全描画資源を同じ読込結果として所有する
struct EffectResource final
{
    EffectAsset asset;
    std::vector<std::shared_ptr<const TextureResource>> textures;
    // 子孫の定義は一度だけ保持する。全階層の描画資源を Root でまとめて所有する
    std::vector<EffectResource> childEffects;
    std::vector<std::shared_ptr<const ModelResource>> models;
    std::vector<std::shared_ptr<const MaterialResource>> materials;
};

/// @brief 読込済み Model と、既定 Material の所有値
struct ModelResource final
{
    ModelAsset asset;
    // MeshPool は Geometry を独立して保持できる。Material の過去世代は Geometry から借用しない
    std::shared_ptr<const MeshData> mesh;
    std::shared_ptr<const MaterialResource> material;
    // V2 のみ。Model の Slot と同順で、既定 Material を割り当てていない Slot は空
    std::vector<std::shared_ptr<const MaterialResource>> materials;
};

/// @brief 保存形式の Scene 本文を所有する。Scene Schema の解析は利用側が行う
struct SceneResource final
{
    std::string assetId;
    MemoryBuffer payload;

    /// @brief SceneResource の所有参照が生存している間だけ本文を借用する
    [[nodiscard]] std::span<const std::byte> bytes() const & noexcept
    {
        return payload.bytes();
    }
    std::span<const std::byte> bytes() const && = delete;
};

/// @brief 同一世代の Project または Pack に対する型別の読み込み経路
/// Callback は異なる ID で並行実行され得る。借用元は Manager と全リクエストより長く保持する
/// Callback から同じ Manager への再入は不可。下位依存の解決は Manager が行う
struct ResourceLoaders final
{
    std::function<Result<std::shared_ptr<const TextureResource>>(const AssetId &)> readTexture;
    std::function<Result<MaterialAsset>(const AssetId &)> readMaterial;
    std::function<Result<ModelData>(const AssetId &)> readModel;
    std::function<Result<AudioClip>(const AssetId &, std::stop_token)> readAudio;
    std::function<Result<EffectAsset>(const AssetId &, std::stop_token)> readEffect;
};

/// @brief 起動時の Loader または実行時の専用 Worker で使う型別の読込経路
/// Stop は共有読込全体の取消を示す。Scene を持たない読込元は readScene を省略できる
/// Callback の捕捉先は Manager の shutdown 完了まで生存させる。Callback は Manager に再入しない
struct AsyncResourceLoaders final
{
    std::function<Result<std::shared_ptr<const TextureResource>>(const AssetId &, std::stop_token)> readTexture;
    std::function<Result<MaterialAsset>(const AssetId &, std::stop_token)> readMaterial;
    std::function<Result<ModelData>(const AssetId &, std::stop_token)> readModel;
    std::function<Result<MemoryBuffer>(const AssetId &, std::stop_token)> readScene;
    std::function<Result<PrefabResource>(const AssetId &, std::stop_token)> readPrefab;
    std::function<Result<std::vector<std::pair<std::string, DataTable>>>(std::stop_token)> readTables;
    std::function<Result<AudioClip>(const AssetId &, std::stop_token)> readAudio;
    std::function<Result<EffectAsset>(const AssetId &, std::stop_token)> readEffect;
    // Play で Editor が描画資源を所有する場合に、幾何や画像を再読込せず定義を参照する
    std::shared_ptr<const AssetCatalog> catalog;
};

/// @brief 一利用者から見た読込の進行状態
enum class ResourceRequestStatus
{
    Loading,
    Ready,
    Failed,
    Cancelled,
};

/// @brief 通常要求を先読みより先に処理し、未開始の先読みを満杯時の退避対象にする
enum class ResourceRequestPriority
{
    Demand,
    Prefetch,
};

/// @brief 専用 Worker の待機件数と、利用者がいない間も保持する CPU 資源量を制限する
/// Worker 実行中の一件は maxQueued に含めない。所有参照を持つ利用者の資源は Cache 上限で破棄しない
struct ResourceStreamingConfig final
{
    std::size_t maxQueued = 256;
    // 既定の 0 は従来どおり弱参照のみ。製品 Host は保持量を明示する
    std::size_t maxCachedBytes = 0;
};

using resourceValue = std::variant<std::shared_ptr<const TextureResource>, std::shared_ptr<const MaterialResource>,
                                   std::shared_ptr<const ModelResource>, std::shared_ptr<const SceneResource>,
                                   std::shared_ptr<const PrefabResource>, std::shared_ptr<const EffectResource>>;

/// @brief 一つの利用者が共有読込と完了済み CPU 資源に対して持つ参照
/// Scene 等の利用者ごとに取得し、破棄、Move 代入、取消でその利用者の参照を返す
/// 同じ Handle の操作は呼出側で直列化する。別 Handle は同じ Asset に対して並行操作できる
/// Manager 停止後も結果を確認でき、取得した資源はそれ自体の所有参照がある間存続する
class ResourceRequest final
{
    friend class ResourceManager;

  public:
    /// @brief まだ利用先へ登録されていない空の参照を作る
    ResourceRequest() noexcept = default;
    /// @brief 利用者の登録を維持したまま移し、移動元を空にする
    ResourceRequest(ResourceRequest &&a_other) noexcept;
    /// @brief 現在の登録を返してから新しい利用者の登録を移す
    ResourceRequest &operator=(ResourceRequest &&a_other) noexcept;
    ResourceRequest(const ResourceRequest &) = delete;
    ResourceRequest &operator=(const ResourceRequest &) = delete;
    /// @brief 他の利用者を残してこの参照を返す
    ~ResourceRequest();

    /// @brief I/O を待たずに状態を返す。空と取消済みの参照は Cancelled とする
    [[nodiscard]] ResourceRequestStatus status() const noexcept;
    /// @brief 読込中は空、成功時は資源の所有参照、失敗・取消時は診断を返す。結果は繰り返し取得できる
    [[nodiscard]] Result<std::optional<resourceValue>> poll() const;
    /// @brief この利用者だけを取り消す。読込中の最後の参照なら下位 I/O に取消を通知する
    /// I/O 終了は待たず、既に poll から取得した所有参照には影響しない
    void cancel() noexcept;

  private:
    /// @brief Manager が登録済みの利用者一件を引き受ける
    explicit ResourceRequest(std::shared_ptr<detail::ResourceRequestRecord> a_record) noexcept;
    /// @brief 同期呼出との互換経路用に、この利用者の結果を待つ
    [[nodiscard]] Result<resourceValue> wait(std::stop_token a_stop) const;

    std::shared_ptr<detail::ResourceRequestRecord> m_record;
};

/// @brief 同じ Asset ID の読み込みを共有し、利用者の所有参照に合わせて CPU 資源を回収する
/// load_* は任意の Thread から呼べる同期 API。Manager の破棄は全呼出しの完了後に行う
/// 取消は呼出側の待機と取得に作用する。共有して開始済みの I/O は他の利用者のために完了させる
/// 失敗は同時要求に伝播し、以後の呼出しでは再試行できる
class ResourceManager final
{
    struct State;
    struct AsyncState;
    class CreateToken final
    {
        friend class ResourceManager;
        CreateToken() = default;
    };

  public:
    /// @brief Project 読込元の定義を Manager の生存中だけ借用する。Pack では空を返す
    [[nodiscard]] const AssetCatalog *source_catalog() const noexcept;

    /// @brief 全型の読込経路がそろった時点で空のキャッシュを公開する
    [[nodiscard]] static Result<std::unique_ptr<ResourceManager>> create(ResourceLoaders a_loaders);

    /// @brief Project や Pack が未選択でも、組み込み Asset を解決できる Manager を作る
    /// 返却値は呼出側が所有する。Project の Asset ID を渡した場合は読込経路の欠損を返す
    [[nodiscard]] static Result<std::unique_ptr<ResourceManager>> create_builtin();

    /// @brief 起動用の一つの Thread で、依存先まで取消可能な同期読込を始める
    /// 読込結果の参照を保持したまま、他の操作が終わってから start_async に移行できる
    [[nodiscard]] static Result<std::unique_ptr<ResourceManager>> create_for_startup(AsyncResourceLoaders a_loaders);

    /// @brief Audio の範囲 Reader を開く。I/O 待機を許容する Thread から使用する
    /// Clip は不用意な全量読込を避けるため汎用 CPU Cache に保持しない
    [[nodiscard]] Result<AudioClip> read_audio(std::string_view a_assetId, std::stop_token a_stop = {}) const;

    /// @brief Emitter と依存 Texture を取得する。I/O 待機を許容する Thread から呼ぶ
    /// Loader の登録は他の読込と同じ規約に従い、返却値が Texture の寿命を保持する
    [[nodiscard]] Result<EffectResource> read_effect(std::string_view a_assetId, std::stop_token a_stop = {});

    /// @brief 読込用 Worker と空の共有キャッシュを作る。Factory は作成中だけ借用する
    [[nodiscard]] static Result<std::unique_ptr<ResourceManager>> create_async(AsyncResourceLoaders a_loaders,
                                                                               ThreadFactory &a_factory,
                                                                               ResourceStreamingConfig a_config = {});
    /// @brief Pack のない旧製品等でも組み込み Asset を同じ非同期経路から解決する
    [[nodiscard]] static Result<std::unique_ptr<ResourceManager>> create_async_builtin(
        ThreadFactory &a_factory, ResourceStreamingConfig a_config = {});

    /// @brief 既存の Loader と生存中の CPU 資源を維持し、実行時の非同期要求を開始する
    /// 他の全操作と直列化し、今後 shutdown を呼ぶ Thread で一度だけ成功させる
    /// 起動に失敗した場合は同期読込を維持する。Factory は呼出中だけ借用する
    /// Cache 上限は追加の保持量だけを制限し、利用者が所有する大きな Asset の成功は妨げない
    [[nodiscard]] Result<void> start_async(ThreadFactory &a_factory, ResourceStreamingConfig a_config = {});

    /// @brief 検証済みの読み込み経路とキャッシュを一意に所有する
    ResourceManager(CreateToken, std::unique_ptr<State> a_state) noexcept;

    /// @brief キャッシュを解放する。返却した CPU 資源は他に所有参照がある間存続する
    ~ResourceManager();

    /// @brief Manager の複製による読み込み経路の共有を禁止する
    ResourceManager(const ResourceManager &) = delete;
    /// @brief Manager の複製による読み込み経路の共有を禁止する
    ResourceManager &operator=(const ResourceManager &) = delete;

    /// @brief Texture の型を照合し、全利用者が同じ不変の内容を参照する
    [[nodiscard]] Result<std::shared_ptr<const TextureResource>> load_texture(const AssetId &a_id,
                                                                             std::stop_token a_stop = {});

    /// @brief Texture まで解決した Material を、依存先の寿命とともに取得する
    [[nodiscard]] Result<std::shared_ptr<const MaterialResource>> load_material(const AssetId &a_id,
                                                                               std::stop_token a_stop = {});

    /// @brief 組み込み ID または Project の Model を、既定 Material の寿命とともに取得する
    [[nodiscard]] Result<std::shared_ptr<const ModelResource>> load_model(const AssetId &a_id,
                                                                         std::stop_token a_stop = {});

    /// @brief 確認済みの Scene ID から本文の共有参照を取得する
    [[nodiscard]] Result<std::shared_ptr<const SceneResource>> load_scene(const AssetId &a_id,
                                                                         std::stop_token a_stop = {});

    /// @brief Prefab の本文と依存索引を共有する。World の生成は呼出側で行う
    [[nodiscard]] Result<std::shared_ptr<const PrefabResource>> load_prefab(const AssetId &a_id,
                                                                           std::stop_token a_stop = {});

    /// @brief Script 開始前に全 Table を読み込み、検証後に読み取り専用の集合として公開する
    /// 呼出側は初回公開を他の Table 操作と直列化する。失敗時は公開せず再試行できる
    [[nodiscard]] Result<void> preload_tables(std::stop_token a_stop = {});
    /// @brief 起動時に確定した Table を ID で借用する。借用先は Manager の破棄まで保持する
    [[nodiscard]] const DataTable *find_table(std::string_view a_assetId) const noexcept;

    /// @brief Scene・Prefab・Model・Material・Texture の読込を待たずに要求し、一利用者分の参照を返す
    /// 複数 Thread から要求できる。失敗・全利用者の取消後は次の要求で再試行する
    /// Demand は未開始 Prefetch を昇格・退避できる。満杯で退避先がなければ queue_full を返す
    [[nodiscard]] Result<ResourceRequest> request(const AssetId &a_id,
                                                  ResourceRequestPriority a_priority = ResourceRequestPriority::Demand);
    /// @brief 生成 Thread で新規要求を止め、実行中の I/O と Worker を回収する
    /// 実行中の未完了要求は取消済みになる。成功済みの資源は利用者が保持できる。繰り返し呼べる
    [[nodiscard]] Result<void> shutdown();

  private:
    /// @brief 選択済みの読込経路と空のキャッシュを一意所有する Manager を作る
    [[nodiscard]] static Result<std::unique_ptr<ResourceManager>> create_source(AsyncResourceLoaders a_loaders,
                                                                                bool a_isStartup = false);
    /// @brief 共通の同期 API でも同じ非同期読込へ参加し、利用者として待機する
    template <class T>
    [[nodiscard]] Result<std::shared_ptr<const T>> wait_for(const AssetId &a_id, std::stop_token a_stop);
    /// @brief 外部の要求と Worker 内の依存先を同じ記録へ結び付ける
    [[nodiscard]] Result<ResourceRequest> subscribe(const AssetId &a_id, bool a_isQueued,
                                                    ResourceRequestPriority a_priority = ResourceRequestPriority::Demand);
    /// @brief 非同期 Worker から要求する場合だけ依存先を同じ Worker で解決する
    [[nodiscard]] Result<EffectResource> read_effect_impl(std::string_view a_assetId, std::stop_token a_stop,
                                                          bool a_isWorker);
    /// @brief Worker 上で型別の CPU 資源を取得する
    [[nodiscard]] Result<resourceValue> load_asset(const AssetId &a_id, std::stop_token a_stop);
    /// @brief Worker 上で依存先を先に実行する。親の取消は依存先の他の利用者に影響させない
    [[nodiscard]] Result<resourceValue> load_dependency(const AssetId &a_id, std::stop_token a_stop);
    /// @brief Worker 開始前に、追加保持する CPU 資源の上限を固定する
    void set_cache_budget(std::size_t a_bytes) noexcept;
    /// @brief 成功した要求だけを有界の追加保持へ登録する。失敗しても読込結果は変えない
    void retain_async(const AssetId &a_id, const resourceValue &a_value) noexcept;
    /// @brief Worker 回収後の追加保持を解放し、外部の所有参照だけを残す
    void clear_cached() noexcept;
    /// @brief 同期 Reader の依存解決と Worker の協調取消で同じ Cache を使用する
    [[nodiscard]] Result<std::shared_ptr<const TextureResource>> load_texture_impl(
        const AssetId &a_id, std::stop_token a_stop);
    [[nodiscard]] Result<std::shared_ptr<const MaterialResource>> load_material_impl(
        const AssetId &a_id, std::stop_token a_stop);
    [[nodiscard]] Result<std::shared_ptr<const ModelResource>> load_model_impl(
        const AssetId &a_id, std::stop_token a_stop);
    [[nodiscard]] Result<std::shared_ptr<const SceneResource>> load_scene_impl(
        const AssetId &a_id, std::stop_token a_stop);
    /// @brief 同じ Prefab ID の本文と索引の取得を共有する
    [[nodiscard]] Result<std::shared_ptr<const PrefabResource>> load_prefab_impl(const AssetId &a_id,
                                                               std::stop_token a_stop);

    std::unique_ptr<State> m_state;
    std::unique_ptr<AsyncState> m_async;
};
} // namespace cue

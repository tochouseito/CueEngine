#pragma once

#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <Assets/ResourceManager.h>
#include <Foundation/CpuMemory.h>
#include <GameRuntime/GameSession.h>
#include <Jobs/JobSystem.h>
#include <Runtime/ObjectPool.h>
#include <Scene/Prefab.h>

#include "GameTimelines.h"

namespace cue
{
/// @brief Scene と Prefab の非同期要求を、World Owner の更新境界へ橋渡しする
/// Worker は ResourceManager に任せ、World と描画資源の公開は Owner 上で直列化する
class SceneStreaming final
{
  public:
    /// @brief 起動 Instance を登録し、Session より長生きする Manager を借用する
    SceneStreaming(ResourceManager &a_assets, SceneInstanceHandle a_startup, SceneLoadingConfig a_config);
    /// @brief 解析 Job に終了を通知する。Job が所有する解析結果は Worker 自身が最後に返す
    ~SceneStreaming();
    /// @brief ScriptSystem の Callback に Scene 操作を割り当てる
    [[nodiscard]] ScriptSceneServices services();
    /// @brief 公開済みの追加 Scene だけを進める。再生位置を別の読み込みと共有しない
    [[nodiscard]] Result<void> advance_timelines(double a_seconds);
    /// @brief 追加 Scene の要求順に演出を収集する。通知開始後の要求は次の Tick に回す
    void collect_timelines(std::vector<TimelineCommand> &a_output);
    /// @brief 更新中に限り、発行元に属する再生状態を借りる
    [[nodiscard]] GameTimelines *timelines(SceneInstanceHandle a_owner) noexcept;
    /// @brief 起動 Scene の公開中は空と環境光の所有を維持する
    [[nodiscard]] bool has_startup() const noexcept { return m_startup.has_value(); }
    /// @brief 起動 Scene の解放後、要求順で最初に残った Scene の環境光を返す
    [[nodiscard]] std::optional<RenderAmbientLight> fallback_ambient() const noexcept;
    /// @brief 環境光と同じ所有元を選び、未設定なら他 Scene の空を継承しない
    [[nodiscard]] const SceneSkyboxView *active_skybox() const noexcept;
    /// @brief Play 用に保持中の追加 Scene を、次の更新で破棄しても読める所有値で返す
    [[nodiscard]] std::vector<LoadedSceneView> loaded_scenes() const;
    /// @brief 実体化した追加 Scene だけを解決し、破棄予約以降の操作を拒否する
    [[nodiscard]] std::optional<SceneInstanceHandle> inspect_instance(std::uint64_t a_ticket) const noexcept;
    /// @brief 描画 ID に対応する公開要求番号を返す。未対応の動的 Prefab は 0
    [[nodiscard]] std::uint64_t inspect_ticket(SceneInstanceHandle a_instance) const noexcept;
    /// @brief 現在の世代に対応する追加 Scene の Bake を返す。Worker に渡すときは所有参照を引き継ぐ
    [[nodiscard]] std::shared_ptr<const std::string> navigation_bake(SceneInstanceHandle a_instance) const noexcept;
    /// @brief 経路と Animation で同じ公開済み Model を使い、World 更新中にファイルを再読込しない
    [[nodiscard]] std::shared_ptr<const ModelResource> model(std::string_view a_id) const noexcept;
    /// @brief 公開済みの骨格を共有し、移動と接地の評価中だけ所有権を保持する
    [[nodiscard]] std::shared_ptr<const SkinnedMeshData> skin(std::string_view a_id) const noexcept;
    /// @brief 公開中の Model だけから再生時間を参照し、更新スレッドではロードしない
    [[nodiscard]] std::optional<float> clip_duration(std::string_view a_id, std::uint16_t a_clip) const noexcept;
    /// @brief 起動世代と追加 Scene が所有する定義を次の advance まで借用する
    [[nodiscard]] const EffectResource *effect(std::string_view a_id) const noexcept;
    /// @brief Scene の保持中は読込済み定義を優先し、Play の未解決分は子孫も Session に固定する
    [[nodiscard]] Result<std::span<const EffectEmitterDesc>> effect_nodes(std::string_view a_assetId);
    /// @brief 公開済みの Sprite に対する所有参照を返す。未読込なら空
    [[nodiscard]] std::shared_ptr<const TextureResource> sprite(std::string_view a_id) const noexcept;
    /// @brief 完了した I/O を確認し、構造公開・回収を World 更新前に確定する
    [[nodiscard]] Result<void> advance(World &a_world, ScriptSystem &a_scripts);
    /// @brief 更新完了後に生存中のプールと通常の Prefab 数を Owner Thread で集計する
    void trace_pool_work(std::uint64_t a_tick) const noexcept;
    /// @brief Scene 破棄の直前にだけ、有効な Script へ未通知の終了を届ける
    [[nodiscard]] static Result<void> end_effects(World &a_world, ScriptSystem &a_scripts,
                                                  std::optional<SceneInstanceHandle> a_owner = {});

  private:
    // 同じ GameRuntime 内で Script と同じ要求・取消・返却の規則を使用する
    friend class TimelinePlayback;
    struct AssetSet final
    {
        std::vector<std::shared_ptr<const ModelResource>> models;
        std::vector<std::shared_ptr<const MaterialResource>> materials;
    };

    /// @brief 更新対象を世代付き Handle で追跡し、公開中の定義と取消可能な新要求を独立に所有する
    struct EffectChange final
    {
        EntityHandle target;
        SceneInstanceHandle owner;
        std::optional<ResourceRequest> pending;
        std::shared_ptr<const EffectResource> active;
    };

    /// @brief 同じ対象の旧要求だけを取り消し、公開中の定義は成功まで変更しない
    [[nodiscard]] Result<bool> change_effect(EntityHandle a_target, SceneInstanceHandle a_owner, std::string_view a_id);
    /// @brief 対象の生存と依存資源の転送を確認してから Effect の時刻と上書きをリセットする
    [[nodiscard]] Result<void> advance_effect_changes(World &a_world, const ScriptSystem &a_scripts);

    struct ParsedDefinition final
    {
        std::variant<std::monostate, Scene, Prefab> value;
        std::vector<AssetId> dependencies;
    };

    struct ParseWork final
    {
        JobHandle job;
        std::stop_source stop;
        std::shared_ptr<ParsedDefinition> output;
    };

    struct Request final
    {
        SceneInstanceHandle owner;
        ResourceRequest file;
        ParsedDefinition definition;
        std::optional<ParseWork> parse;
        // 依存 I/O はフレームをまたぐ。最終参照を返すまで Asset の予算を占有する
        std::pmr::vector<ResourceRequest> dependencies{cpu_memory_resource(CpuMemoryUse::Asset)};
        std::size_t dependencyIndex = 0;
        AssetSet assets;
        std::vector<std::shared_ptr<const EffectResource>> effects;
        std::vector<std::shared_ptr<const TextureResource>> sprites;
        std::optional<SceneInstanceHandle> instance;
        std::optional<Error> error;
        std::uint32_t status = CUE_SCRIPT_ASSET_LOADING;
        std::optional<RenderAmbientLight> ambient;
        SceneSkyboxView skybox;
        std::shared_ptr<const Scene> inspectedScene;
        GameTimelines timelines;
        std::shared_ptr<const std::string> navigationBake;
        bool isPrefab = false;
        bool isTimelineSpawn = false;
        bool willUnload = false;
        // Pool は Scene 単位で所有する。待機中の個体しかない場合も依存を公開し続ける
        std::optional<ObjectPoolSettings> poolSettings;
        std::unique_ptr<ObjectPool> pool;

        /// @brief 通常の実体と、貸出中の Prefab の世代を同じ所有権検査で扱う
        [[nodiscard]] bool owns(SceneInstanceHandle a_instance) const noexcept
        {
            return instance == a_instance || (pool && pool->current_lease(a_instance).has_value());
        }
    };

    // 同じ対象・Slot の要求は最新の一件だけ。Owner の世代と描画中の資源は別々に保持する
    struct VisualChange final
    {
        EntityHandle target;
        SceneInstanceHandle owner;
        std::int32_t slot = -1;
        std::uint32_t state = CUE_VISUAL_IDLE;
        AssetSet active;
        Request candidate;
        bool clearing = false;
    };
    [[nodiscard]] Result<std::uint32_t> change_visual(EntityHandle a_target, SceneInstanceHandle a_owner,
        std::int32_t a_slot, std::uint32_t a_operation, std::string_view a_id);
    [[nodiscard]] Result<void> advance_visuals(World &a_world);
    [[nodiscard]] Result<bool> publish_visual(VisualChange &a_change, class MeshRendererComponent &a_mesh);

    /// @brief I/O を共有し、公開までは要求元の Instance に紐付ける
    [[nodiscard]] Result<std::uint64_t> request(SceneInstanceHandle a_owner, std::string_view a_id, AssetKind a_kind);
    /// @brief 読込、公開、取消の状態を待機せず返す
    [[nodiscard]] Result<std::uint32_t> status(std::uint64_t a_ticket) const;
    /// @brief 公開済み Instance または診断を返す
    [[nodiscard]] Result<SceneInstanceHandle> instance(std::uint64_t a_ticket) const;
    /// @brief 未公開要求だけを取り消し、既存 Instance の寿命は変更しない
    [[nodiscard]] Result<void> cancel(std::uint64_t a_ticket);
    /// @brief 対象 Instance だけを次の境界で破棄する
    [[nodiscard]] Result<void> unload(SceneInstanceHandle a_instance);
    /// @brief 読込と依存公開を既存の Prefab 要求に委ね、容量設定を要求ごとに保持する
    [[nodiscard]] Result<std::uint64_t> prepare_pool(SceneInstanceHandle a_owner, std::string_view a_id,
                                                    ObjectPoolSettings a_settings);
    /// @brief 更新中は空きがなければ空の Entity を返す。増設は次の更新境界まで待つ
    [[nodiscard]] Result<EntityHandle> acquire_pool(std::uint64_t a_ticket);
    /// @brief Scene 自身または所有するプールの破棄予約を調べる
    [[nodiscard]] bool will_unload(SceneInstanceHandle a_owner) const noexcept;
    /// @brief 親 Scene の寿命を伝播し、待機枠の復元と遅延増設を行う
    [[nodiscard]] Result<void> advance_pools(World &a_world);
    /// @brief Runtime 設定で参照された Material を所属 Instance の寿命まで保持して描画へ公開する
    [[nodiscard]] Result<void> retain_material(SceneInstanceHandle a_owner,
                                               std::shared_ptr<const MaterialResource> a_material);
    /// @brief CPU 読込が完了した要求を次の段階へ進め、待機中なら false を返す
    [[nodiscard]] Result<bool> prepare(Request &a_request);
    /// @brief 読込済み本文から World を借りずに定義と直接依存を作る
    [[nodiscard]] static Result<ParsedDefinition> parse_definition(const resourceValue &a_resource,
        const std::function<Result<Scene>(const SceneResource &)> &a_parseScene);
    /// @brief 解析 Job を投入または回収し、定義を取得できたときだけ true を返す
    [[nodiscard]] Result<bool> prepare_definition(Request &a_request);
    /// @brief 解析済み定義を実体化し、描画資源と同時に公開する。準備中なら false を返す
    [[nodiscard]] Result<bool> activate(World &a_world, const ScriptSystem &a_scripts, Request &a_request);
    /// @brief 準備中の候補を保持し、次の更新で描画準備から続ける
    [[nodiscard]] Result<bool> prepare_assets(Request &a_request);
    /// @brief 未公開の候補だけを捨てる。必要なら同じ要求が次回に準備をやり直す
    void cancel_prepared_assets();
    /// @brief 起動 Scene、公開済み Instance、追加する候補に必要な資源を集計する
    [[nodiscard]] AssetSet collect_assets(const Request *a_addition, bool a_applyUnloads) const;
    /// @brief Startup と動的 Instance が共有する描画資源を重複なく公開する
    [[nodiscard]] Result<void> publish(const Request *a_addition = nullptr, bool a_applyUnloads = false);
    /// @brief 失敗・取消の情報だけを残し、保持していた CPU 資源を返す
    void finish(Request &a_request, std::uint32_t a_status, std::optional<Error> a_error = {});
    /// @brief 取消済みの要求から照会に必要な番号と所有世代だけを残す
    void compact_cancelled() noexcept;
    /// @brief 期限切れまたは別の状態なら空を返す
    [[nodiscard]] std::optional<SceneInstanceHandle> cancelled_owner(std::uint64_t a_ticket) const noexcept;

    struct CancelledRequest final
    {
        std::uint64_t ticket;
        SceneInstanceHandle owner;
    };

    ResourceManager &m_assets;
    SceneLoadingConfig m_config;
    std::optional<SceneInstanceHandle> m_startup;
    /// @brief 起動 Scene を優先し、破棄後は公開されている非 Prefab のうち最小の要求番号を選ぶ
    [[nodiscard]] const Request *active_request() const noexcept;
    AssetSet m_startupAssets;
    AssetSet m_published;
    std::map<std::string, MaterialProgram, std::less<>> m_projectPrograms;
    std::pmr::map<std::uint64_t, Request> m_requests{cpu_memory_resource(CpuMemoryUse::Asset)};
    std::pmr::vector<CancelledRequest> m_cancelled{cpu_memory_resource(CpuMemoryUse::Asset)};
    bool m_hasCancelled = false;
    std::pmr::vector<EffectChange> m_effectChanges{cpu_memory_resource(CpuMemoryUse::Asset)};
    // prepareAssets は Request のアドレスを照合する。別要求の追加で既存のアドレスを変えない
    std::pmr::list<VisualChange> m_visualChanges{cpu_memory_resource(CpuMemoryUse::Asset)};
    bool m_retireVisuals = false;
    // Script の初期化時から描画・音声と同じ定義を再利用し、Frame ごとの再読込を避ける
    std::map<std::string, std::vector<EffectEmitterDesc>, std::less<>> m_effectTemplates;
    struct PreparedAssets final
    {
        const Request *request;
        AssetSet assets;
    };
    std::optional<PreparedAssets> m_preparedAssets;
    std::uint64_t m_nextTicket = 1;
    bool m_willUnloadStartup = false;
};
} // namespace cue

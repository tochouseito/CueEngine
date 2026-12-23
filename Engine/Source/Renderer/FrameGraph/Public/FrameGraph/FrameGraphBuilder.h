#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Foundation/Result.h>
#include <RHI/GpuResource.h>
#include <RHI/GpuResourcePool.h>
#include <RHI/PipelineManager.h>
#include <RHI/Queue.h>

namespace cue
{
/// @brief 一つの Graph 内だけで有効な論理 Resource の非所有 Handle
struct FrameGraphResourceHandle final
{
    // Graph が再生成されたときに古い論理 Handle を区別する識別子
    std::uint64_t graphId = 0;
    std::uint32_t index = 0;

    /// @brief 未設定の Handle か判定する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return graphId != 0;
    }
};

/// @brief 一つの Graph 内だけで有効な Pass の非所有 Handle
struct FrameGraphPassHandle final
{
    std::uint64_t graphId = 0;
    std::uint32_t index = 0;

    /// @brief 未設定の Handle か判定する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return graphId != 0;
    }
};

/// @brief Pass が論理 Resource に行う Access
enum class FrameGraphAccess
{
    Read,
    Write,
};

/// @brief Backend 型を公開せずに Resource の GPU 使用状態を宣言する
enum class FrameGraphResourceState
{
    Common,
    GenericRead,
    CopySource,
    CopyDestination,
    ShaderRead,
    PixelShaderRead,
    NonPixelShaderRead,
    UnorderedAccess,
    IndirectArgument,
    RenderTarget,
    DepthRead,
    DepthWrite,
    Present,
};

/// @brief Color / Depth の記録開始時に先行内容を必要とするかを示す
enum class FrameGraphLoad
{
    Preserve,
    Clear,
    Discard,
};

/// @brief Auto は後続の読み取りがなく、外部にも渡さない一時描画先だけ破棄する
enum class FrameGraphStore
{
    Auto,
    Preserve,
    Discard,
};

/// @brief 初期化は Texture の最適化 Clear 値を使い、破棄後の参照は許さない
struct FrameGraphAttachment final
{
    FrameGraphLoad load = FrameGraphLoad::Preserve;
    FrameGraphStore store = FrameGraphStore::Auto;
};

/// @brief 一つの Pass が Resource を使う契約
struct FrameGraphUse final
{
    // この使用宣言が参照する論理 Resource
    FrameGraphResourceHandle resource;
    // 読み書きの競合と Pass 間依存を決める Access
    FrameGraphAccess access = FrameGraphAccess::Read;
    // Pass の実行中に必要な GPU Resource State
    FrameGraphResourceState state = FrameGraphResourceState::Common;
    // 未指定の場合、初期化と破棄は従来どおり Pass 自身が管理する
    std::optional<FrameGraphAttachment> attachment;
};

/// @brief Pass 前または Graph 終了時に必要な同期の種類
enum class FrameGraphBarrierKind
{
    Transition,
    UnorderedAccess,
};

/// @brief Backend が Native Barrier へ変換する論理計画
struct FrameGraphBarrierPlan final
{
    FrameGraphBarrierKind kind = FrameGraphBarrierKind::Transition;
    FrameGraphResourceHandle resource;
    FrameGraphResourceState before = FrameGraphResourceState::Common;
    FrameGraphResourceState after = FrameGraphResourceState::Common;
};

/// @brief 実行順を確定した Pass と先行 Pass を所有する
struct FrameGraphPassPlan final
{
    FrameGraphPassHandle handle;
    std::string name;
    QueueType queue = QueueType::Graphics;
    std::vector<FrameGraphUse> uses;
    // この Pass より先に完了すべき Pass の論理 Handle
    std::vector<FrameGraphPassHandle> dependencies;
    // Pass 本体の前に記録する状態遷移
    std::vector<FrameGraphBarrierPlan> barriersBefore;
    // 後続 Queue へ渡す前に記録する状態遷移
    std::vector<FrameGraphBarrierPlan> barriersAfter;
    // 宣言済みの出力以外の副作用がない Pass だけを除外候補にする
    bool allowsCulling = false;
    // 同じ Queue が続く場合も手前の独立区間を先に提出できる境界
    bool startsSubmission = false;
};

/// @brief 実行順における論理 Resource の使用区間を所有する
struct FrameGraphResourcePlan final
{
    FrameGraphResourceHandle handle;
    std::string name;
    GpuResourceKind kind = GpuResourceKind::Buffer;
    GpuBufferDesc bufferDesc;
    // 記録前に必要な Byte 数を返す。固定 Buffer には指定しない
    std::function<std::uint64_t()> frameBufferSize;
    GpuTexture2DDesc textureDesc;
    // true の Resource は Graph 内で生成せず外部実体を借用する
    bool isImported = false;
    /// Pool と Resource は Plan と GPU 完了より長く生存させる。nullptr は Pool 外の Resource
    IGpuResourcePool *pool = nullptr;
    // 外部 ResourcePool 内の実体を識別する世代付き Handle
    GpuResourceHandle poolHandle;
    // 再利用する一時資源も Graph 終了時に初期条件へ戻すか
    bool restoreFinalState = false;
    // false の一時資源は Placed のまま、同じ物理領域を他の資源と共有しない
    bool allowsAliasing = true;
    /// Build で集約した用途。記録時に全 Pass を再走査しない
    bool isWritten = false;
    /// Transition / UAV State は Read 宣言でも他 Graph の同時 State 使用を排他する
    bool needsExclusiveStateAccess = false;
    bool needsRenderTarget = false;
    bool needsDepthStencil = false;
    bool needsUnorderedAccess = false;
    FrameGraphResourceState initialState = FrameGraphResourceState::Common;
    FrameGraphResourceState finalState = FrameGraphResourceState::Common;
    // 使用開始の実行順 Index。未使用 Resource は値を持たない
    std::optional<std::size_t> firstUse;
    // 最後に参照する実行順 Index。Alias の再利用判定に使う
    std::optional<std::size_t> lastUse;
    // 内部で作成する Resource だけに宣言した用途を反映する
    bool infersUsage = false;
    // 内容の保存を要求しない可変 Buffer だけが他の論理 Handle への再割り当てを許す
    bool allowsRecycling = false;
    // 物理実体の作成 State と分け、最初の記録が要求する State を保持する
    std::optional<FrameGraphResourceState> firstUseState;
};

/// @brief 実行順で使用期間が重ならず、同じ物理領域を共有できる候補
struct FrameGraphAliasSlotPlan final
{
    GpuResourceKind kind = GpuResourceKind::Buffer;
    // 同じ物理領域を順に使う Resource の一覧
    std::vector<FrameGraphResourceHandle> resources;
};

/// @brief Queue 間依存に対応する提出元の区間と診断用 Pass 位置
struct FrameGraphSubmissionWait final
{
    std::size_t producer = 0;
    std::size_t consumerPass = 0;
    std::uint32_t producerHandle = 0;
};

/// @brief 同じ Queue に一括提出する Pass 範囲。実 Queue と Fence は実行ごとに解決する
struct FrameGraphSubmission final
{
    std::size_t firstPass = 0;
    std::size_t passCount = 0;
    QueueType queue = QueueType::Graphics;
    std::vector<FrameGraphSubmissionWait> waits;
};

/// @brief 初期 Graphics、Pass 区間、最終 Graphics の順に実行する不変の提出計画
struct FrameGraphSubmissionPlan final
{
    std::vector<FrameGraphSubmission> ranges;
    bool usesSingleGraphics = true;
    bool hasInitialGraphics = false;
    // 最終 Graphics の前に各 Queue の最後の提出を待つ
    std::optional<std::size_t> lastCompute;
    std::optional<std::size_t> lastCopy;
};

/// @brief Builder の宣言を検証した時点の実行順と Resource 寿命を所有する
///
/// Builder を変更・破棄しても Plan の値は有効。使用区間は Pass Index の両端を含む
/// Alias Slot は直列 Queue の実行順を前提とする。物理配置と Barrier は Backend が決める
class FrameGraphPlan final
{
  public:
    /// @brief 同じ Build 結果を複写した Plan で共有する識別子を返す
    [[nodiscard]] std::uint64_t id() const noexcept;

    /// @brief 除外前の Pass 数を返す。Handle で引く配列はこの大きさを使う
    [[nodiscard]] std::size_t declared_pass_count() const noexcept;

    /// @brief 実行順に並んだ Pass を返す
    [[nodiscard]] const std::vector<FrameGraphPassPlan> &passes() const noexcept;

    /// @brief この Build に含まれる Pass から確定した Queue 提出範囲と依存を借用する
    [[nodiscard]] const FrameGraphSubmissionPlan &submissions() const noexcept
    {
        return m_submissions;
    }

    /// @brief Handle の Index 順に並んだ Resource と寿命を返す
    [[nodiscard]] const std::vector<FrameGraphResourcePlan> &resources() const noexcept;

    /// @brief 一時 Resource の非重複寿命から作った共有候補を返す
    [[nodiscard]] const std::vector<FrameGraphAliasSlotPlan> &alias_slots() const noexcept;

    /// @brief 外部 Resource と再利用する固定 Resource を終了 State に戻す Barrier を返す
    [[nodiscard]] const std::vector<FrameGraphBarrierPlan> &final_barriers() const noexcept;

    /// @brief 他 Queue が扱えない開始 State と並列 Read の開始遷移を Graphics で先行記録する
    [[nodiscard]] const std::vector<FrameGraphBarrierPlan> &initial_barriers() const noexcept;

  private:
    friend class FrameGraphBuilder;

    /// @brief 検証済み Pass と Resource の Snapshot だけを所有する
    FrameGraphPlan(std::vector<FrameGraphPassPlan> a_passes, std::vector<FrameGraphResourcePlan> a_resources,
                   std::vector<FrameGraphAliasSlotPlan> a_aliasSlots,
                   std::vector<FrameGraphBarrierPlan> a_finalBarriers,
                   std::vector<FrameGraphBarrierPlan> a_initialBarriers, std::uint64_t a_id,
                   std::size_t a_declaredPassCount, FrameGraphSubmissionPlan a_submissions) noexcept;

    std::uint64_t m_id = 0;
    std::size_t m_declaredPassCount = 0;
    std::vector<FrameGraphPassPlan> m_passes;
    std::vector<FrameGraphResourcePlan> m_resources;
    std::vector<FrameGraphAliasSlotPlan> m_aliasSlots;
    std::vector<FrameGraphBarrierPlan> m_finalBarriers;
    std::vector<FrameGraphBarrierPlan> m_initialBarriers;
    FrameGraphSubmissionPlan m_submissions;
};

/// @brief Graph Build 中の生成依頼先を型付きで非所有参照する
struct FrameGraphBuildContext final
{
    IPipelineManager &pipelines;
    /// @brief Graph の破棄まで生存する Manager を借用する
    [[nodiscard]] IPipelineManager &get_pipeline_manager() const noexcept
    {
        return pipelines;
    }
};

/// @brief Pass と論理 Resource の宣言から依存順と使用区間を構築する
///
/// Builder は呼出側が所有し、操作は同一 Thread で直列化する。失敗時は既存の宣言を維持する
/// 生成した Handle はこの Builder の Graph ID にだけ有効で、Plan は独立した Snapshot になる
class FrameGraphBuilder final
{
    struct CreateToken final
    {
    };

  public:
    /// @brief create だけが Builder を構築する
    explicit FrameGraphBuilder(CreateToken) noexcept;

    /// @brief 他 Graph と混同しない ID を発行する
    [[nodiscard]] static Result<std::unique_ptr<FrameGraphBuilder>> create();
    /// @brief Graph の破棄まで維持する非所有の生成基盤を受け取る
    [[nodiscard]] static Result<std::unique_ptr<FrameGraphBuilder>> create(const FrameGraphBuildContext &a_context);
    /// @brief Build で生成した Pipeline、Shader、Root の解放を Manager に依頼する
    ~FrameGraphBuilder();
    /// @brief setup から Root Signature の生成を依頼する
    [[nodiscard]] Result<RootSignatureHandle> create_root_signature(RootSignatureDesc a_desc);
    /// @brief setup から Shader Blob の生成を依頼する
    [[nodiscard]] Result<ShaderBlobHandle> create_shader_blob(ShaderCompileDesc a_desc);
    /// @brief setup から Graphics Pipeline の生成を依頼する
    [[nodiscard]] Result<PipelineStateHandle> create_graphics_pipeline(GraphicsPipelineStateDesc a_desc);
    /// @brief setup から Compute Pipeline の生成を依頼する
    [[nodiscard]] Result<PipelineStateHandle> create_compute_pipeline(ComputePipelineStateDesc a_desc);
    /// @brief 同じ Graph の Texture 記述を Pipeline の描画先 Format 設定へ使う
    [[nodiscard]] Result<GpuTexture2DDesc> texture_desc(FrameGraphResourceHandle a_handle) const;

    /// @brief FinalColorTexture を固定登録した本番用 Graph Builder を作る
    ///
    /// 生成した Handle は Builder の寿命中だけ有効で、物理 Texture は Backend が枠ごとに作る
    [[nodiscard]] static Result<std::unique_ptr<FrameGraphBuilder>> create_main(
        GpuTexture2DDesc a_finalColor, const FrameGraphBuildContext *a_context = nullptr);

    /// @brief 本番用 Graph に固定した FinalColorTexture の論理 Handle を返す
    [[nodiscard]] FrameGraphResourceHandle final_color() const noexcept;

    FrameGraphBuilder(const FrameGraphBuilder &) = delete;
    FrameGraphBuilder &operator=(const FrameGraphBuilder &) = delete;

    /// @brief Default Buffer を論理的な一時 Resource として登録する
    [[nodiscard]] Result<FrameGraphResourceHandle> create_transient_buffer(GpuBufferDesc a_desc);

    /// @brief 名前を付けて一時 Buffer を登録する。Alias を禁止して固有の GPU アドレスを保持できる
    [[nodiscard]] Result<FrameGraphResourceHandle> create_transient_buffer(std::string a_name, GpuBufferDesc a_desc,
                                                                          bool a_allowsAliasing = true);

    /// @brief 再利用時に必要量まで増設できる専用 Default Buffer を登録する
    /// Callback は記録 Thread で呼び、現在の Frame の必要量を返す。a_desc は最小容量を指定する
    [[nodiscard]] Result<FrameGraphResourceHandle> create_growing_buffer(
        std::string a_name, GpuBufferDesc a_desc, std::function<std::uint64_t()> a_frameBufferSize,
        bool a_allowsRecycling = false);

    /// @brief 二次元 Texture を論理的な一時 Resource として登録する
    [[nodiscard]] Result<FrameGraphResourceHandle> create_transient_texture2d(GpuTexture2DDesc a_desc);

    /// @brief 名前を付けて一時 Texture を登録する
    [[nodiscard]] Result<FrameGraphResourceHandle> create_transient_texture2d(std::string a_name,
                                                                              GpuTexture2DDesc a_desc);

    /// @brief 使用 Pass から UAV の要否を推論する一時 Default Buffer を登録する
    [[nodiscard]] Result<FrameGraphResourceHandle> create_inferred_buffer(std::string a_name, std::uint64_t a_byteSize);

    /// @brief 形式から Depth、実行する Pass から RTV / SRV を決める一時 Texture を登録する
    [[nodiscard]] Result<FrameGraphResourceHandle> create_inferred_texture2d(std::string a_name, GpuTexture2DDesc a_desc);

    /// @brief 既定の Heap 別生成 State にあり、同じ State へ返す外部 Buffer を登録する
    [[nodiscard]] Result<FrameGraphResourceHandle> import_buffer(std::string a_name, GpuBufferDesc a_desc);

    /// @brief 外部 Buffer の開始・終了 State を登録する。物理 Bind は後続段階で行う
    [[nodiscard]] Result<FrameGraphResourceHandle> import_buffer(GpuBufferDesc a_desc,
                                                                 FrameGraphResourceState a_initial,
                                                                 FrameGraphResourceState a_final);

    /// @brief 名前付きの Pool 所有 Buffer を Graph に取り込む
    [[nodiscard]] Result<FrameGraphResourceHandle> import_buffer(std::string a_name, GpuBufferDesc a_desc,
                                                                 FrameGraphResourceState a_initial,
                                                                 FrameGraphResourceState a_final);

    /// @brief Back Buffer などの外部 Texture の開始・終了 State を登録する
    [[nodiscard]] Result<FrameGraphResourceHandle> import_texture2d(GpuTexture2DDesc a_desc,
                                                                    FrameGraphResourceState a_initial,
                                                                    FrameGraphResourceState a_final);

    /// @brief 名前付きの外部 Texture を Graph に取り込む
    [[nodiscard]] Result<FrameGraphResourceHandle> import_texture2d(std::string a_name, GpuTexture2DDesc a_desc,
                                                                    FrameGraphResourceState a_initial,
                                                                    FrameGraphResourceState a_final);

    /// @brief Pool 所有 Buffer を世代付き Handle で取り込む。Pool と Resource は Graph より長く生存させる
    [[nodiscard]] Result<FrameGraphResourceHandle> import_pool_buffer(std::string a_name, IGpuResourcePool &a_pool,
                                                                      GpuResourceHandle a_poolHandle,
                                                                      GpuBufferDesc a_desc,
                                                                      FrameGraphResourceState a_initial,
                                                                      FrameGraphResourceState a_final);

    /// @brief Pool 所有 Texture を世代付き Handle で取り込む。Pool と Resource は Graph より長く生存させる
    [[nodiscard]] Result<FrameGraphResourceHandle> import_pool_texture2d(std::string a_name, IGpuResourcePool &a_pool,
                                                                         GpuResourceHandle a_poolHandle,
                                                                         GpuTexture2DDesc a_desc,
                                                                         FrameGraphResourceState a_initial,
                                                                         FrameGraphResourceState a_final);

    /// @brief Legacy の get_texture と同様、先に登録した名前を検索する
    [[nodiscard]] Result<FrameGraphResourceHandle> get_texture(std::string_view a_name) const;

    /// @brief Legacy の get_buffer と同様、先に登録した名前を検索する
    [[nodiscard]] Result<FrameGraphResourceHandle> get_buffer(std::string_view a_name) const;

    /// @brief 診断に使う名前を持つ Pass を追加する
    [[nodiscard]] Result<FrameGraphPassHandle> add_pass(std::string a_name, QueueType a_queue = QueueType::Graphics);

    /// @brief Pass 内の Resource Access と必要 State を一度だけ登録する
    ///
    /// Read／Write と State の不整合、Resource 種類に合わない State は拒否する
    [[nodiscard]] Result<void> use(FrameGraphPassHandle a_pass, FrameGraphResourceHandle a_resource,
                                   FrameGraphAccess a_access, FrameGraphResourceState a_state);

    /// @brief FrameGraph が実行中の describe_resources から Resource 使用を宣言する
    [[nodiscard]] Result<void> use(FrameGraphResourceHandle a_resource, FrameGraphAccess a_access,
                                   FrameGraphResourceState a_state);

    /// @brief 指定 Pass の Color / Depth 出力と開始・終了操作を登録する
    [[nodiscard]] Result<void> write_attachment(FrameGraphPassHandle a_pass, FrameGraphResourceHandle a_resource,
                                               FrameGraphAttachment a_attachment);

    /// @brief describe_resources 中の描画先を宣言する。記録は FrameGraph::execute_pass で行う
    [[nodiscard]] Result<void> write_attachment(FrameGraphResourceHandle a_resource, FrameGraphAttachment a_attachment);

    /// @brief 副作用が宣言済みの書き込みだけである Pass に未使用時の除外を許可する
    [[nodiscard]] Result<void> allow_pass_culling(FrameGraphPassHandle a_pass);

    /// @brief describe_resources を呼び出している Pass に未使用時の除外を許可する
    [[nodiscard]] Result<void> allow_pass_culling();

    /// @brief 異なる Queue へ渡す処理の前後で提出を分け、独立作業の並行実行を優先する
    /// 一時 Resource の Queue 間 Alias は無効化するため、使用 Heap が増える場合がある
    void set_async_compute_enabled(bool a_isEnabled) noexcept;

    /// @brief 名前付きの出力先が外部 Texture または FinalColor であることを確認する
    [[nodiscard]] Result<FrameGraphResourceHandle> get_export_target(std::string_view a_name) const;

    /// @brief a_pass を a_before より後に実行する制約を登録する
    [[nodiscard]] Result<void> depends_on(FrameGraphPassHandle a_pass, FrameGraphPassHandle a_before);

    /// @brief Hazard と明示依存を検証し、安定した直列順と使用区間を返す
    ///
    /// 同じ Builder は失敗後も修正して再 Build できる。Build 自体は宣言を変更しない
    [[nodiscard]] Result<FrameGraphPlan> build() const;

    /// @brief Graph が Pass の Index 対応を確認するため現在数を返す
    [[nodiscard]] std::size_t pass_count() const noexcept;

  private:
    friend class FrameGraph;

    /// @brief Graph Build の生成物を回収し、途中失敗では未回収 Handle を残す
    [[nodiscard]] Result<void> release_build_pipelines();

    /// @brief Pass の資源宣言範囲を開始する
    void begin_pass(FrameGraphPassHandle a_pass) noexcept;

    /// @brief Pass の資源宣言範囲を終了する
    void end_pass() noexcept;

    /// @brief Resource 宣言を追加し、この Graph にだけ有効な Handle を返す
    [[nodiscard]] Result<FrameGraphResourceHandle> add_resource(FrameGraphResourcePlan a_resource);

    /// @brief この Builder に属する Resource Handle か判定する
    [[nodiscard]] bool owns(FrameGraphResourceHandle a_handle) const noexcept;

    /// @brief この Builder に属する Pass Handle か判定する
    [[nodiscard]] bool owns(FrameGraphPassHandle a_handle) const noexcept;

    IPipelineManager *m_pipelineManager = nullptr;
    bool m_isBuildingPipelines = false;
    bool m_isAsyncComputeEnabled = false;
    std::vector<RootSignatureHandle> m_createdRoots;
    std::vector<ShaderBlobHandle> m_createdShaders;
    std::vector<PipelineStateHandle> m_createdPipelines;
    std::uint64_t m_graphId = 0;
    FrameGraphResourceHandle m_finalColor;
    std::optional<FrameGraphPassHandle> m_currentPass;
    std::vector<FrameGraphResourcePlan> m_resources;
    std::vector<FrameGraphPassPlan> m_passes;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> m_dependencies;
};
} // namespace cue

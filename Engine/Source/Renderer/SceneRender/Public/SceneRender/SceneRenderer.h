#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/DiffuseIbl.h>
#include <Assets/MaterialProperties.h>
#include <Assets/ModelAsset.h>
#include <Assets/TextureData.h>
#include <FrameGraph/FrameGraph.h>
#include <Math/Vector3.h>
#include <Math/Vector4.h>
#include <RenderData/EffectParticleSettings.h>
#include <RenderData/MaterialProgram.h>
#include <RenderData/RenderScene.h>
#include <RenderData/SceneDisplay.h>
#include <RenderData/SceneLightingMode.h>

namespace cue
{
class JobSystem;
class IBackend;

/// @brief GPU Texture の現行世代が設定予算を超える要求を表す診断
inline constexpr std::string_view k_textureBudgetError = "SceneRenderer.texture_budget";

/// @brief Scene Renderer の二番目の描画結果を読む Pass と共有する資源名
inline constexpr char k_secondaryViewColor[] = "SecondaryViewColor";

/// @brief 主 View に重ねるワールド空間の線分。色は表示用 RGBA
using SceneDebugLine = RenderLine;

inline constexpr std::size_t k_maxSceneDebugLines = 4096;

/// @brief 視錐台の完全に外にある描画候補を、どの粒度と実行先で除外するか指定する
enum class SceneFrustumCulling
{
    Off,
    Cpu,
    CpuSection,
    CpuMeshlet,
    // Classic の GPU 間接描画で View ごとに区画の視錐台判定と LOD を選択する
    // CPU Hi-Z または Wireframe 等で使えない場合は CpuSection で処理する
    GpuSection,
};

/// @brief 描画候補を間接描画引数へ変換する実行先
enum class SceneIndirectBuild
{
    Gpu,
    Cpu,
};

/// @brief メッシュを直接シェーディングするか、可視プリミティブを先に記録するかを指定する
enum class SceneMeshMode
{
    Classic,
    Modern,
};

/// @brief Rasterizer へ Triangle を供給する Shader を選ぶ
enum class SceneGeometryMode
{
    VertexShader,
    MeshShader,
};

/// @brief 全 View の直接光に適用する拡散反射の方式
enum class SceneDiffuseModel
{
    Lambert,
    HalfLambert,
};

/// @brief 両 View の Mesh 材質と Masked の切り抜きに適用する補間方式
enum class SceneTextureFilter : std::uint32_t
{
    Trilinear,
    Point,
    Anisotropic2x,
    Anisotropic4x,
    Anisotropic8x,
    Anisotropic16x,
    Count
};

/// @brief Classic Forward の静的 Mesh で一回の Pixel Shader が担当する画素数
enum class SceneShadingRate
{
    Full,
    Horizontal2,
    Vertical2,
    Quad,
};

/// @brief 領域モードでは左上を原点とする正規化座標を両 View の解像度に合わせる
struct SceneShadingRateSettings final
{
    SceneShadingRate rate = SceneShadingRate::Full;
    bool isRegional = false;
    std::array<float, 2> center{0.5f, 0.5f};
    std::array<float, 2> size{0.5f, 0.5f};

    /// @brief NaN を含む無効な範囲は Frame 公開前に拒否する
    [[nodiscard]] bool is_valid() const noexcept
    {
        return rate >= SceneShadingRate::Full && rate <= SceneShadingRate::Quad &&
               center[0] >= 0.0f && center[0] <= 1.0f && center[1] >= 0.0f && center[1] <= 1.0f &&
               size[0] > 0.0f && size[0] <= 1.0f && size[1] > 0.0f && size[1] <= 1.0f;
    }

    /// @brief 同じ設定なら同じ GPU 枠に残る転送元を再利用できる
    [[nodiscard]] bool operator==(const SceneShadingRateSettings &) const noexcept = default;
};

/// @brief 静的な不透明／Masked Mesh に対する任意の Inline RayQuery。いずれも既定では無効
struct SceneRayLighting final
{
    bool shadows = false;
    bool occlusion = false;
    bool reflections = false;
    bool pathTracing = false;
    bool denoise = false;
    // 同一設定でも Editor から明示的に蓄積をやり直せる
    std::uint32_t resetRevision = 0;
    // Scene と Game が共有する World 固定の 8×4×8 格子。カメラを動かしても履歴を保つ
    bool diffuseGi = false;
    bool showProbes = false;
    std::array<float, 3> probeCenter{};
    float probeSpacing = 2.0f;
    float giIntensity = 1.0f;
    float probeHistory = 0.9f;
    int pathBounces = 3;
};

/// @brief 光源候補を構築する経路。タイルは奥行き全域を扱う Deferred 用の二次元分割
enum class SceneLightList
{
    CpuClusters,
    GpuClusters,
    GpuTiles
};

/// @brief 一度の選択要求に限り共有する。Main は ready の acquire 後だけ結果を読む
struct ScenePickQuery final
{
    // 画面左上は (-1, 1)。登録後に要求座標を変更しない
    math::float2 ndc{};
    // 同じ Frame の objects に対する添字。背景を選んだ場合は空
    std::optional<std::size_t> objectIndex;
    math::float2 pixelCenter{};
    math::float2 depthGradient{};
    float depth = 1.0f;
    std::atomic<bool> ready = false;
};

/// @brief 固定容量の Atlas 内で光源ごとの解像度を決める。設定変更は公開フレーム境界で適用する
struct SceneShadowSettings final
{
    bool useCascades = false;
    float cascadeDistance = 64.0f;
    // 0 から順に最大解像度、その 1/2、その 1/4 を使用する
    unsigned directionalReduction = 0;
    unsigned spotReduction = 0;
    unsigned pointReduction = 0;
    bool softFilter = false;
    // 平行光の影のうち受光面に近い遮蔽だけ、通常の PCF より狭い Bias で再評価する
    bool contactShadows = false;
    float contactDistance = 0.25f;
    float contactStrength = 0.8f;

    /// @brief Tile が 0 になる前に公開を止める
    [[nodiscard]] bool is_valid() const noexcept
    {
        return cascadeDistance >= 1.0f && cascadeDistance <= 10000.0f &&
               directionalReduction <= 2 && spotReduction <= 2 && pointReduction <= 2 &&
               contactDistance >= 0.001f && contactDistance <= 2.0f && contactStrength >= 0.0f && contactStrength <= 1.0f;
    }
};

/// @brief 現在の View で粗い遮蔽深度の生成に使える範囲。どちらかの件数が 0 の場合は選別しない
struct SceneHiZBudget final
{
    std::uint32_t maxOccluders = 48;
    std::uint32_t maxTriangles = 196'608;
    double minimumProjectedRadius = 0.045;
};

/// @brief 同じ Snapshot から必要な描画だけを作る。補助 Camera を指定しなければ本来の Camera を使う
struct SceneRenderViews final
{
    bool isPrimaryVisible = true;
    bool isSecondaryVisible = false;
    std::optional<RenderCameraData> primaryCamera;
    std::vector<SceneDebugLine> debugLines;
    bool isWireframe = false;
    // 同じ Frame の SceneRenderSnapshot::objects の位置
    std::optional<std::size_t> outlinedObject;
    // 描画中に設定が変わっても、公開時点の値を両 View が使う
    SceneFrustumCulling frustumCulling = SceneFrustumCulling::Off;
    SceneIndirectBuild indirectBuild = SceneIndirectBuild::Gpu;
    SceneLightingMode lightingMode = SceneLightingMode::Forward;
    bool useIncrementalUploads = false;
    bool lod = false;
    float lodBias = 0.0f;
    bool useOcclusionCulling = false;
    SceneMeshMode meshMode = SceneMeshMode::Classic;
    SceneGeometryMode geometryMode = SceneGeometryMode::VertexShader;
    // Mesh Shader の起動前に、View の外側にある Meshlet を GPU で落とす
    bool gpuMeshletFrustumCulling = false;
    // Mesh Shader の起動前に、全 Triangle が背面を向く Meshlet を GPU で落とす
    bool gpuMeshletConeCulling = false;
    // 永続 Model に保存した距離 LOD を使う。未設定 Model の自動 LOD とは独立
    bool useAuthoredLods = true;
    // View ごとの画面端補正と最遠距離の Billboard を独立して切り替える
    bool useScreenEdgeLod = false;
    bool useBillboardLod = false;
    // Frame 公開時に両 View の Clustered Forward / Deferred へ同じ分割数を渡す
    SceneClusterGrid clusterGrid{};
    // Classic の GPU 間接描画で、同じ Frame の Depth から View ごとに候補を絞る
    bool useGpuOcclusionCulling = false;
    // Classic の GPU 間接 Mesh Shader で、同じ View と Frame の Depth から Meshlet を除外する
    bool gpuMeshletOcclusionCulling = false;
    // Mesh Shader 内で背面 Triangle を除き、表面に使う頂点の属性だけを処理する
    bool gpuMeshletTriangleCulling = false;
    SceneDiffuseModel diffuseModel = SceneDiffuseModel::Lambert;
    std::optional<RenderCameraData> effectPreviewCamera;
    std::vector<RenderEffectEmitter> effectPreviewEmitters;
    EffectPreviewSettings effectPreview;
    std::vector<RenderPointLight> effectPreviewLights;
    std::vector<RenderSpotLight> effectPreviewSpotLights;
    // 表示中の Scene と Game に、UI より前に同じ Frame の設定で適用する
    bool isVignetteEnabled = false;
    // Scene View と Game View が同じ Frame の姿勢を参照する
    double animationTimeSeconds = 0.0;
    // 未指定の Play と製品はシミュレーション時刻を使用し、ポーズ中の雨や波も止める
    std::optional<double> weatherTimeSeconds;
    // 両 View が Frame 全体で同じ背景 Asset を参照する。nullptr は既定の背景色
    std::shared_ptr<const TextureResource> skybox;
    float skyboxRotationRadians = 0.0f;
    float skyboxIntensity = 1.0f;
    // 回転は背景と共有し、露出調整は照明と背景で分ける
    std::optional<diffuseIblCoefficients> diffuseIbl;
    float diffuseIblIntensity = 1.0f;
    // 背景は Mip 0、鏡面 IBL は粗さ別 Mip を同じ Cube から読む
    bool hasPrefilteredSkybox = false;
    float specularIblIntensity = 0.0f;
    // Scene View に骨格を表示する Object の Snapshot 内位置。通常の描画と同じ姿勢を使う
    std::optional<std::size_t> boneDebugObject;
    // Scene View に当該 Frame の深度 Atlas を重ねる
    bool showShadowAtlas = false;
    // GPU Hi-Z の候補判定の前に、同じ World 区画をまとめて調べる
    bool useGpuCellOcclusionCulling = false;
    float gpuOcclusionCellSize = 8.0f;
    SceneDisplay primaryDisplay = SceneDisplay::Lit;
    // Editor の Game View の論理画面。0 なら従来どおり出力寸法に合わせる
    std::uint32_t gameWidth = 0;
    std::uint32_t gameHeight = 0;
    ScenePostProcess postProcess{};
    SceneLightList lightList = SceneLightList::CpuClusters;
    // カメラ距離の対数で不透明バッチの手前順を決める。半透明の奥からの合成順は変えない
    bool useLogDepthBatches = false;
    // 前回の深度で隠れた Instance だけを今回の深度で再判定する
    bool useTemporalHiZ = false;
    SceneShadingRateSettings shadingRate{};
    SceneRayLighting rayLighting{};
    SceneShadowSettings shadows{};
    std::shared_ptr<ScenePickQuery> primaryPick;
    SceneTextureFilter textureFilter = SceneTextureFilter::Trilinear;
    // 完了済みの GPU 時間から Host が選んだ倍率。固定設定では参照しない
    float dynamicScale = 1.0f;
    bool resetHistory = false;
    SceneHiZBudget hiZBudget{};
    // Scene と Game で共通の一枠。独立した Effect Editor のプレビューは消費しない
    std::uint32_t effectParticleBudget = k_maxViewEffectParticles;
};

/// @brief Main Graph の既定 Clear を使う構成と、ビュー内で Clear する構成を指定する
struct SceneRenderPassOptions final
{
    bool hasSecondaryView = false;
    bool shouldClearPrimaryColor = false;
    bool enablePrimaryDebug = false;
    // 有効な Graph は両方の PSO と GBuffer を用意し、Frame 境界で照明方式を切り替えられる
    bool enableDeferred = false;
    // 非対応 Adapter では未指定とし、対応時だけ Visibility Buffer と Resolve Pass を用意する
    bool enableModern = false;
    // 対応 Adapter では Classic / Forward の Geometry PSO を切り替え可能にする
    bool enableMeshShader = false;
    bool enableEffectPreview = false;
    // 高精度な描画先と画面効果を使う場合に限り、追加の Texture と PSO を確保する
    bool enablePostProcessing = false;
    // 対応機でのみ RayQuery 用の PSO を準備する。実行時の有効化は View 側で行う
    bool enableRayLighting = false;
    // 製品の描画には選択用ターゲットも専用 PSO も作らない
    bool enablePrimaryPicking = false;
    // 影も雨の遮蔽も使わない Graph は最小深度だけを用意する。変更には Graph の再構成が必要
    bool enableShadowAtlas = true;
};

/// @brief 一つの Geometry の Index 列で描く連続範囲と、その範囲の既定 Material
struct SceneMeshSection final
{
    std::uint32_t firstIndex = 0;
    std::uint32_t indexCount = 0;
    std::string materialSlotId;
    std::optional<std::string> materialAssetId;
};

/// @brief 元の ModelMesh が占める、共有 Geometry 内の連続した描画区画
struct SceneModelMeshRange final
{
    std::uint32_t firstSection = 0;
    std::uint32_t sectionCount = 0;
    std::uint32_t firstVertex = 0;
    std::uint32_t vertexCount = 0;

    /// @brief Geometry 世代の再公開時に同じ区画構成か確認する
    [[nodiscard]] bool operator==(const SceneModelMeshRange &) const noexcept = default;
};

/// @brief Project の永続 Mesh ID と CPU Geometry。Section が空の場合は全 Index を一度に描く
struct SceneMeshDesc final
{
    std::string assetId;
    std::shared_ptr<const MeshData> mesh;
    std::vector<SceneMeshSection> sections;
    std::vector<SceneModelMeshRange> modelMeshes;
    std::vector<ModelLodLevel> lodLevels;
};

/// @brief 検証済み Model の各 SubMesh を、同じ Geometry を使う描画範囲へ平坦化する
[[nodiscard]] inline SceneMeshDesc make_scene_mesh_desc(const ModelAsset &a_model,
                                                        std::shared_ptr<const MeshData> a_mesh)
{
    SceneMeshDesc result{a_model.assetId, std::move(a_mesh)};
    result.lodLevels = a_model.lodLevels;
    result.modelMeshes.reserve(a_model.meshes.size());
    for (const auto &mesh : a_model.meshes)
    {
        result.modelMeshes.push_back({static_cast<std::uint32_t>(result.sections.size()),
                                      static_cast<std::uint32_t>(mesh.submeshes.size()),
                                      mesh.firstVertex, mesh.vertexCount});
        for (const auto &subMesh : mesh.submeshes)
        {
            const auto slot = std::ranges::find(a_model.materialSlots, subMesh.materialSlotId, &ModelMaterialSlot::id);
            result.sections.push_back({subMesh.firstIndex, subMesh.indexCount, subMesh.materialSlotId,
                                       slot == a_model.materialSlots.end() ? std::nullopt : slot->materialAssetId});
        }
    }
    if (result.sections.empty() && result.mesh && a_model.materialAssetId)
    {
        result.sections.push_back({0, result.mesh->index_count(), "default", a_model.materialAssetId});
    }
    return result;
}

/// @brief Asset ID から GPU Material へ解決する描画入力。Texture は UUID と内容で再利用する
struct SceneMaterialDesc final
{
    std::string assetId;
    std::array<float, 4> baseColor{1.0f, 1.0f, 1.0f, 1.0f};
    std::shared_ptr<const TextureResource> texture;
    std::optional<MetallicRoughness> metallicRoughness;
    // 線形 Texture の G に粗さ、B に金属度を格納し、それぞれの係数へ乗算する
    std::shared_ptr<const TextureResource> metallicRoughnessTexture;
    MaterialAlpha alpha;
    std::shared_ptr<const TextureResource> normalTexture;
    std::shared_ptr<const TextureResource> emissiveTexture;
    std::shared_ptr<const TextureResource> occlusionTexture;
    SurfaceLayers layers;
    std::shared_ptr<const TextureResource> anisotropyTexture;
    std::shared_ptr<const TextureResource> coatNormalTexture;
    // 固定入力の旧材質は命令領域を確保しない
    std::shared_ptr<const MaterialProgram> program;
};

/// @brief 現 Texture Table の枠数と GPU 資源の合計。枠数には未指定用の予約枠も含む
struct SceneTextureUsage final
{
    std::uint32_t tableSlots = 0;
    std::uint32_t residentCount = 0;
    std::uint64_t residentBytes = 0;
};

/// @brief Frame ID に対応する所有 Snapshot と、Graph へ注入する MeshPass の生成を管理する
/// Backend より先に停止する。Main の publish と Render の render_frame は内部で同期する
/// create_pass / discard_pending / shutdown は CPU / GPU を静止した Owner Thread で呼ぶ
class ISceneRenderer
{
  public:
    /// @brief Graph の停止後に GPU Mesh の新規利用を止める
    virtual ~ISceneRenderer() = default;
    /// @brief Snapshot と Mesh 所有の複製を禁止する
    ISceneRenderer(const ISceneRenderer &) = delete;
    /// @brief Snapshot と Mesh 所有の複製を禁止する
    ISceneRenderer &operator=(const ISceneRenderer &) = delete;
    /// @brief Owner Thread で描画定義の世代を置き換える。空なら既定 Material だけに戻す
    /// 変更した GPU 資源の転送完了まで待つ。失敗時と公開済み Frame は旧世代を保持する
    [[nodiscard]] virtual Result<void> set_materials(std::span<const SceneMaterialDesc> a_materials) = 0;
    /// @brief Owner Thread で Project Mesh を置き換える。初期化時に登録した Cube は保持する
    /// 転送完了まで待ち、失敗時と公開済み Frame は旧世代を保持する
    [[nodiscard]] virtual Result<void> set_meshes(std::span<const SceneMeshDesc> a_meshes) = 0;
    /// @brief Owner Thread で Project Mesh と Material を同じ世代として公開する
    /// set_meshes / set_materials と同じ寿命契約を持ち、いずれかの転送に失敗すると旧世代を維持する
    [[nodiscard]] virtual Result<void> set_assets(std::span<const SceneMeshDesc> a_meshes,
                                                 std::span<const SceneMaterialDesc> a_materials) = 0;
    /// @brief Owner Thread が任意の Mesh LOD を準備・照会し、Copy 完了後の Frame に公開する
    /// Worker ありなら CPU 準備を待たない。false を返す間は LOD0 で描画できる
    /// 無効時は未公開の準備を取り消す。JobSystem は準備を照会する間だけ借用する
    [[nodiscard]] virtual Result<bool> update_mesh_lods(bool a_enabled, JobSystem *a_jobs = nullptr) = 0;
    /// @brief Owner Thread で入力を取り込み、現在の描画を保ったまま次の世代の転送を始める
    /// 準備は一件ずつ行う。入力の借用は呼出中だけで Material 単独更新とは交差させない
    /// Worker を持つ JobSystem は準備の照会中に借用する。停止時は先に要求を取消して Job を回収する
    [[nodiscard]] virtual Result<void> begin_asset_update(std::span<const SceneMeshDesc> a_meshes,
        std::span<const SceneMaterialDesc> a_materials, JobSystem *a_jobs = nullptr) = 0;
    /// @brief 完了を待たずに準備を進め、両方の転送が済んだ場合だけ true を返す
    [[nodiscard]] virtual Result<bool> poll_asset_update() = 0;
    /// @brief Owner Thread で準備済みの資源を一括公開する。既存 Frame の所有世代は変えない
    [[nodiscard]] virtual Result<void> commit_asset_update() = 0;
    /// @brief 未公開の資源を採用せず、提出済みの転送は完了まで Renderer 側で保持する
    virtual void cancel_asset_update() noexcept = 0;
    /// @brief 公開済みの Texture Table の使用量を返す。旧 Frame と転送中の世代は集計に含めない
    [[nodiscard]] virtual SceneTextureUsage texture_usage() const = 0;
    /// @brief Owner Thread で次の Material 世代の Copy を提出する。入力の借用は呼出中だけ
    /// 同時に一件だけ準備できる。set_* と交差させず、次の世代は poll_material_update が公開する
    [[nodiscard]] virtual Result<void> begin_material_update(std::span<const SceneMaterialDesc> a_materials,
                                                             JobSystem *a_jobs = nullptr) = 0;
    /// @brief Owner Thread で Copy Fence を待たずに照会し、完了した新世代を次の Frame から公開する
    /// true は公開済みまたは未要求、false は転送中。失敗時は従来の世代を維持する
    [[nodiscard]] virtual Result<bool> poll_material_update() = 0;
    /// @brief Main から採用 Frame の描画値を一度だけ渡す。最大 64 未消費 Frame を保持する
    [[nodiscard]] virtual Result<void> publish_frame(std::uint64_t a_frame, SceneRenderSnapshot a_snapshot,
                                                    SceneRenderViews a_views = {}) = 0;
    /// @brief 同じ Frame の Snapshot を選択し、記録 Callback 復帰後は取消・失敗でも回収する
    /// Callback は同じ Thread で Graph を実行する。再入・並行 render_frame は禁止する
    [[nodiscard]] virtual Result<void> render_frame(std::uint64_t a_frame,
                                                    const std::function<Result<void>()> &a_record) = 0;
    /// @brief FinalColor と必要なら二番目の描画先へ描く Pass を登録する。失敗した Graph は破棄する
    [[nodiscard]] virtual Result<void> add_passes(FrameGraph &a_graph, SceneRenderPassOptions a_options = {}) = 0;
    /// @brief 直前の Graph 構築で拒否された任意機能を停止する。再構築で復旧を試せる場合だけ true を返す
    [[nodiscard]] virtual bool recover_setup_failure(const Error &a_error) noexcept = 0;
    /// @brief 現在の Device が Modern の描画に必要な Shader Model と Binding Tier を満たすか返す
    [[nodiscard]] virtual bool supports_modern() const noexcept = 0;
    /// @brief 直近の公開フレームに Visibility Buffer 非対応の Masked 描画があったか
    [[nodiscard]] virtual bool has_masked_draws() const noexcept = 0;
    /// @brief 現在の Device が Classic / Forward の Mesh Shader 描画を選択できるか返す
    [[nodiscard]] virtual bool supports_mesh_shader() const noexcept = 0;
    /// @brief 0 は非対応、1 は固定レート、2 以上は領域別レートが利用できる
    [[nodiscard]] virtual std::uint32_t shading_rate_tier() const noexcept = 0;
    /// @brief 現在の Device で DXR 1.1 の Inline RayQuery が利用可能か返す
    [[nodiscard]] virtual bool supports_inline_ray_tracing() const noexcept = 0;
    /// @brief Frame 排出後の再構成で未消費 Snapshot を破棄する
    [[nodiscard]] virtual Result<void> discard_pending() = 0;
    /// @brief Graph 破棄後に Snapshot を回収して MeshHandle を退役する。繰返し呼べる
    [[nodiscard]] virtual Result<void> shutdown() = 0;

  protected:
    /// @brief Backend の Factory だけが具体 Renderer を生成する
    ISceneRenderer() = default;
};

/// @brief 常駐と転送一時領域の独立した予算。未指定の転送枠は従来の自動計算を使う
struct SceneMemoryBudget final
{
    std::uint64_t textureBytes = k_textureDataByteLimit;
    std::optional<std::uint64_t> uploadBytes;
};

/// @brief Editor の既定 Cube と指定した予算を使う。Backend の利用と停止順は既定 Factory と同じ
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend,
                                                                          SceneMemoryBudget a_budget);
/// @brief 製品向けに転送予算も指定する。Cube は呼出中だけ借用し、Backend より先に停止する
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend,
                                                                          const MeshData *a_builtinCube,
                                                                          SceneMemoryBudget a_budget);

/// @brief Backend に対応する Scene 描画実装を作り、固定 Asset ID の Cube と既定 Material を転送する
/// 呼出中 Backend を直列利用し、返された Renderer と全 MeshPass を Backend より先に停止する
/// 両方の転送完了後に Renderer を返し、失敗時は途中の登録を停止処理で回収する
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend);
/// @brief 固定 Asset ID の Cube を作成し、GPU Texture の現行世代の予算を Byte で設定する
/// Backend の利用と停止順は既定予算の Factory と共通
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend,
                                                                          std::uint64_t a_textureBudgetBytes);
/// @brief 起動 Scene が取得済みの Cube Geometry と既定 Material を使い、転送完了後に Renderer を返す
/// Geometry は呼出中だけ借用する。nullptr では Cube の GPU 資源を作らず、その ID の描画要求を拒否する
/// 呼出中 Backend を直列利用し、返された Renderer と全 MeshPass を Backend より先に停止する
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend,
                                                                          const MeshData *a_builtinCube);
/// @brief 起動時に GPU Texture の現行世代の予算を Byte で設定する。0 は Texture を登録しない
/// 対応 GPU と Cook 済み拡張 Shader が揃う場合は拡張 Table を使用する
/// 旧 Frame と Copy 提出が保持する世代は完了まで残るため、移行中の実使用量は一時的に予算を超え得る
[[nodiscard]] Result<std::unique_ptr<ISceneRenderer>> create_scene_renderer(IBackend &a_backend,
                                                                          const MeshData *a_builtinCube,
                                                                          std::uint64_t a_textureBudgetBytes);
} // namespace cue

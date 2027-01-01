#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Assets/BuiltinMesh.h>
#include <Assets/DiffuseIbl.h>
#include <Assets/EffectAsset.h>
#include <Audio/AudioSystem.h>
#include <Editor/EditorApplication.h>
#include <EditorHost/EditorHost.h>
#include <EditorUi/EditorUi.h>
#include <RenderData/EffectParticleSettings.h>
#include <SceneRender/SceneRenderer.h>
#include <SceneRender/SceneResolution.h>
#include <ScriptPlay/PlayClient.h>
#include <WindowsHost/RuntimeSceneTextures.h>
#include <WindowsHost/SceneAssets.h>

#include "EditorAssetBrowser.h"
#include "EditorInputSettings.h"
#include "EditorPlayHierarchy.h"
#include "EditorScriptController.h"
#include "SceneViewDebug.h"

namespace cue
{
/// @brief Effect Editor の試聴専用。Play の音量・出力・再生時間には干渉しない
class EditorEffectPreviewAudio final
{
  public:
    /// @brief Catalog や FileSystem の破棄・交換の前に、借用中の読み込みを終了する
    void reset();
    /// @brief 表示中かつ明示的に試聴を有効にした Preview の進んだ時間だけを評価する
    void update(const EditorEffectPreview *a_preview, const AssetCatalog *a_catalog, IFileSystem *a_files,
                EditorLanguage a_language, std::string &a_notice);

  private:
    /// @brief 音声 Thread から UI に触れず、同じ試聴中にログを繰り返さない
    void report(const Error &a_error);

    std::optional<double> m_previous;
    bool m_unavailable = false;
    bool m_warned = false;
    std::atomic<bool> m_failed{false};
    // Worker が参照する診断用の Atomic よりも先に破棄する
    std::unique_ptr<IAudioSystem> m_output;
};

/// @brief 直近に準備した描画 Asset の ID を保持し、通常 Frame での再読込を避ける
struct EditorRenderAssetIds final
{
    std::set<std::string, std::less<>> meshes;
    std::set<std::string, std::less<>> materials;
    std::set<std::string, std::less<>> effectTextures;

    /// @brief Object の直接 Material と Slot 上書きが登録済みか確認する
    [[nodiscard]] bool contains(const RenderObjectData &a_object) const
    {
        return (a_object.meshId == k_cubeMeshId || meshes.contains(a_object.meshId)) &&
               (!a_object.materialId || materials.contains(*a_object.materialId)) &&
               std::ranges::all_of(a_object.materialSlotOverrides,
                                   [&](const auto &a_slot) { return materials.contains(a_slot.materialAssetId); });
    }
};

/// @brief 編集正本と Panel の一時状態を所有し、Native Window は稼働中だけ借用する
struct EditorHost::EditingState final
{
    /// @brief Modal の応答まで所有し、File 選択時の借用を Frame 間へ持ち越さない
    struct PendingChange final
    {
        DocumentChangeKind kind;
        std::optional<Path> file;
        bool shouldSaveProjectEdits = false;
    };
    std::unique_ptr<EditorApplication> application;
    std::unique_ptr<EditorUi> ui;
    Window *window = nullptr;
    std::vector<EditorAction> actions;
    std::optional<EditorSceneViewSurface> lastSurface;
    struct PendingPick final
    {
        std::shared_ptr<ScenePickQuery> query;
        ScenePickRequest input;
        EditorSceneViewCamera camera;
        std::vector<std::string> objectIds;
        std::string sceneId;
        std::uint64_t revision;
        bool isPlay;
    };
    std::optional<PendingPick> pendingPick;
    bool useGpuPicking = true;
    std::string error;
    std::string notice;
    EffectModuleLibrary effectLibrary;
    EditorLanguage language = EditorLanguage::English;
    SceneFrustumCulling frustumCulling = SceneFrustumCulling::Off;
    SceneIndirectBuild indirectBuild = SceneIndirectBuild::Gpu;
    SceneLightingMode lightingMode = SceneLightingMode::Forward;
    SceneDiffuseModel diffuseModel = SceneDiffuseModel::Lambert;
    std::uint32_t effectParticleBudget = k_maxViewEffectParticles;
    bool isVignetteEnabled = false;
    ScenePostProcess postProcess{};
    std::chrono::steady_clock::time_point weatherStart = std::chrono::steady_clock::now();
    SceneResolution resolution;
    std::string lastRenderScene;
    bool lastRenderWasPlay = false;
    SceneShadowSettings shadows{};
    SceneClusterGrid clusterGrid;
    SceneLightList lightList = SceneLightList::CpuClusters;
    SceneMeshMode meshMode = SceneMeshMode::Classic;
    SceneGeometryMode geometryMode = SceneGeometryMode::VertexShader;
    SceneShadingRateSettings shadingRate{};
    SceneTextureFilter textureFilter = SceneTextureFilter::Trilinear;
    SceneRayLighting rayLighting{};
    bool gpuMeshletFrustumCulling = false;
    bool gpuMeshletConeCulling = false;
    bool gpuMeshletOcclusionCulling = false;
    bool gpuMeshletTriangleCulling = false;
    bool useIncrementalUploads = false;
    bool lod = false;
    bool useAuthoredLods = true;
    bool useScreenEdgeLod = false;
    bool useBillboardLod = false;
    bool isLodPreparing = false;
    float lodBias = 0.0f;
    bool useOcclusionCulling = false;
    bool useGpuOcclusionCulling = false;
    SceneHiZBudget hiZBudget{};
    bool useGpuCellOcclusionCulling = false;
    bool useTemporalHiZ = false;
    bool useLogDepthBatches = false;
    float gpuOcclusionCellSize = 8.0f;
    EditorInputSettings inputSettings;
    bool isCloseConfirmed = false;
    bool isDiagnosticsVisible = false;
    std::optional<PendingChange> pendingChange;
    std::vector<std::pair<std::string, std::string>> sceneRecoveries;
    std::string activeRecoverySlot;
    std::optional<std::uint64_t> sceneRecoveryRevision;
    std::chrono::steady_clock::time_point nextSceneRecovery{};
    std::vector<EditorAssetFolder> assetFolders;
    std::vector<EditorAssetTrashEntry> assetTrash;
    std::vector<TextureAsset> textures;
    std::vector<std::shared_ptr<const AnimationController>> animationControllers;
    std::vector<std::string> changedControllers;
    std::vector<MaterialAsset> materialAssets;
    std::optional<MaterialAsset> previewMaterial;
    std::vector<EditorMaterialChoice> materials;
    std::vector<EditorScriptReferenceChoice> scriptReferences;
    std::optional<std::uint64_t> timelineCheckedRevision;
    std::string timelineDiagnostic;
    std::vector<EditorAsset> scriptSources;
    std::vector<DataTableAsset> dataTables;
    std::vector<AudioAsset> audioClips;
    std::vector<ModelAsset> models;
    std::vector<SceneViewMeshBounds> meshBounds;
    std::unique_ptr<AssetCatalog> assetCatalog;
    std::shared_ptr<const EditorRetargetData> retarget;
    EditorEffectPreviewAudio previewAudio;
    EditorRenderAssetIds registeredRenderAssets;
    EditorRenderAssetIds requestedRenderAssets;
    std::vector<SceneMaterialDesc> renderMaterials;
    RuntimeSceneTextures runtimeTextures;
    std::unordered_map<std::string, std::shared_ptr<const TextureResource>> playTextures;
    /// @brief 表示中の Play が指定した画像だけを共有し、欠落した場合は元の Material を残す
    void resolve_play_textures(IFileSystem &a_files, std::span<const PlayTextureOverride> a_overrides,
                               std::span<RenderObjectData> a_objects);
    std::shared_ptr<const ProjectTextureCache> textureCache;
    std::string skyboxTextureId;
    std::shared_ptr<const TextureResource> skyboxTexture;
    std::optional<diffuseIblCoefficients> skyboxDiffuseIbl;
    bool hasCheckedSkyboxDiffuseIbl = false;
    std::shared_ptr<const TextureResource> skyboxSpecularIbl;
    bool hasCheckedSkyboxSpecularIbl = false;
    std::optional<EditorScriptRemoval> scriptRemoval;
    bool isScriptUsagePreview = false;
    bool needsAssetRefresh = true;
    bool needsRenderAssetRefresh = false;

    /// @brief 両方の Play 開始とプレビュー終了で、保存済みのマテリアルを再登録する
    void end_material_preview()
    {
        if (previewMaterial)
        {
            previewMaterial.reset();
            needsRenderAssetRefresh = true;
        }
    }

    bool wasEditorForeground = false;
    std::unique_ptr<PlayClient> play;
    // Play 時点の Scene 設定を保持し、実行中の変更を編集正本へ混ぜない
    std::optional<SceneDescriptor> playScene;
    EditorPlayHierarchy playHierarchy;
    std::vector<std::optional<std::size_t>> playParents;
    std::unordered_map<std::string, std::size_t> playObjectIndices;
    std::optional<std::uint64_t> appliedViewTick;
    // Editor の Camera だけを上書きし、編集用 / 実行用 World の Camera は変更しない
    std::optional<math::floatTransform> sceneViewCamera;
    GameBuildTarget buildTarget;
    GameAppSettings appSettings;
    bool canSaveAppSettings = true;
    bool previewAppRendering = false;
    GameDisplayPreview gameDisplay;
    // ゲーム音声は Play のプロセスが所有する。停止時に未照会へ戻す
    HardwareManager playHardware;
    DisplaySettings lastPlayDisplay;
    DisplaySettings displayBeforePlay;
    std::string buildStatusText;
    std::unique_ptr<EditorScriptController> scripts;
    std::string scriptStatusText;
    GameBuildConfiguration gameConfiguration = GameBuildConfiguration::Development;
    bool isGameBuildRequired = true;
    std::optional<std::string> gitHead;
    std::chrono::steady_clock::time_point nextGitCheck{};
    bool isGitReloadPending = false;
    std::optional<Path> sceneBeforeCheckout;
    // 構成ごとに実際に Build した HEAD を保持し、同じ出力 Path に残る旧 DLL を拒否する
    std::unordered_map<std::string, std::array<bool, 3>> staleBranchBuilds;
};

} // namespace cue

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Assets/AssetCatalog.h>
#include <Assets/DataTable.h>
#include <Assets/EffectAsset.h>
#include <Assets/MaterialProperties.h>
#include <Assets/ModelAsset.h>
#include <Editor/EditorApplication.h>
#include <EditorUi/EditorAssets.h>
#include <EditorUi/EditorLanguage.h>
#include <Foundation/Result.h>
#include <Math/Transform.h>
#include <Math/Vector2.h>
#include <ProjectBuild/BuildTarget.h>
#include <ProjectBuild/GameAppSettings.h>
#include <ProjectBuild/GameBuild.h>
#include <RenderData/EffectParticleSettings.h>
#include <RenderData/SceneDisplay.h>
#include <RenderData/SkeletalAnimationData.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
struct AnimationController;
struct AssetPackagePlan;
struct ModelResource;

/// @brief UI が要求する操作。Native Dialog / World / FileSystem の実行は Host と Editor が担当する
enum class EditorActionKind
{
    OpenProject,
    NewScene,
    OpenScene,
    SaveScene,
    SaveSceneAs,
    RestoreSceneRecovery,
    DiscardSceneRecovery,
    AddCube,
    AddGameUi,
    AddBuiltinMesh,
    DeleteObject,
    RenameObject,
    ReparentObject,
    SelectObject,
    BeginTransformEdit,
    PreviewTransform,
    CommitTransformEdit,
    CancelTransformEdit,
    Undo,
    Redo,
    ToggleDiagnostics,
    ReloadShaders,
    Exit,
    ConfirmSaveChanges,
    ConfirmDiscardChanges,
    CancelDocumentChange,
    ReloadScripts,
    Play,
    Stop,
    AddScript,
    MigrateScript,
    RemoveScript,
    MoveScriptUp,
    MoveScriptDown,
    SetScriptEnabled,
    SetScriptProperty,
    SetGameBuildTarget,
    SaveGameAppSettings,
    BuildGame,
    CancelGameBuild,
    RunGame,
    OpenIde,
    OpenScriptSource,
    BuildScripts,
    DebugPlay,
    CancelScriptOperation,
    SetPlayTransform,
    SetSceneViewCamera,
    SetGameViewCamera,
    SetGameConfiguration,
    CreateScript,
    SetLanguage,
    RefreshAssets,
    EditAssetFiles,
    OpenAssetScene,
    CreatePrefab,
    CreatePrefabVariant,
    AddAssetPrefab,
    UpdatePrefab,
    UpdateAllPrefabs,
    EditPrefab,
    InspectScriptRemoval,
    ConfirmScriptRemoval,
    CancelScriptRemoval,
    ImportTexture,
    ImportDataTable,
    SetMaterial,
    SetMaterialSlot,
    ImportModel,
    ReimportModelWithMaterial,
    ImportModelScene,
    ImportStaticFbxScene,
    ImportFbxNodeHierarchy,
    PreviewMaterial,
    EndMaterialPreview,
    SetMaterialProperties,
    AddAssetModel,
    AddComponent,
    RemoveComponent,
    SetComponentValues,
    ResetScriptValues,
    PasteScriptValues,
    PickSceneObject,
    SetSceneAmbientLight,
    SetAudioMixer,
    ImportAudio,
    SetAudioLoop,
    SetModelLodLevels,
    CreateEffect,
    SaveEffect,
    ImportPanoramaCubemap,
    SetSceneSkybox,
    LoadAnimationRetarget,
    SaveAnimationRetarget,
    RefreshAssetPlan,
    SetPackageInclusion,
    CreateMaterial,
    SetAnimationController,
    BakeNavigation,
    ClearNavigationBake,
    EditTimeline,
};

/// @brief 転送元の Model 本体を保持せず、Inspector の対応編集に必要な骨名だけを公開する
struct EditorRetargetData final
{
    std::string targetId;
    AnimationRetarget profile;
    std::vector<std::string> sourceJoints;
};

/// @brief UI の借用が終わった後に適用できる所有値の操作要求
struct EditorAction final
{
    EditorActionKind kind = EditorActionKind::SelectObject;
    // PickSceneObject では画像上の Camera 候補を表す。候補がない場合は空
    std::string objectId;
    math::floatTransform transform;
    std::string scriptTypeId;
    std::uint32_t scriptLine = 1;
    std::string scriptInstanceId;
    ScriptPropertyValue property;
    bool isEnabled = true;
    GameBuildTarget buildTarget;
    // Play 用 Game DLL の構成。製品アプリの Build Target とは独立して選ぶ
    GameBuildConfiguration gameConfiguration = GameBuildConfiguration::Development;
    std::string scriptName;
    EditorLanguage language = EditorLanguage::English;
    Path assetPath;
    PrefabEdit prefabEdit;
    EditorAssetOperation assetOperation = EditorAssetOperation::Rename;
    std::string assetDestination;
    std::string tableNamesAssetId;
    // 空は既定 Material へ戻す
    std::string materialAssetId;
    bool isDecal = false;
    std::string materialSlotId;
    std::string objectName;
    std::string builtinMeshId;
    // 空は Scene のルートへ移動する
    std::string parentObjectId;
    EditorComponentKind component{};
    editorComponentValues componentValues;
    std::vector<ScriptPropertyValue> scriptValues;
    // 左下 (-1, -1)・右上 (1, 1) を基準とする Scene View 画像の押下位置
    math::float2 scenePickNdc;
    std::optional<SceneAmbientLightDescriptor> ambientLight;
    AudioMixerSettings audioMixer;
    std::uint64_t loopStartFrame = 0;
    TextureColorSpace textureColorSpace = TextureColorSpace::Srgb;
    std::array<float, 4> materialBaseColor{};
    std::optional<MetallicRoughness> materialMetallicRoughness;
    std::optional<std::string> baseColorTexture;
    std::optional<std::string> metallicRoughnessTexture;
    std::optional<MaterialAlpha> materialAlphaOverride;
    std::uint64_t loopEndFrame = 0;
    GameAppSettings appSettings;
    std::vector<ModelLodLevel> modelLodLevels;
    std::optional<EffectAsset> effectAsset;
    std::optional<SceneSkyboxDescriptor> skybox;
    EditorSelectionMode selectionMode = EditorSelectionMode::Replace;
    bool deleteSelection = false;
    MaterialSurface materialSurface;
    std::string recoverySlot;
    std::optional<AnimationRetarget> retarget;
    std::string packageAssetId;
    bool includeInPackage = false;
    // null は選択 Object からの解除、空の ID は Host で新規発行、同一 ID は共有定義の更新
    std::shared_ptr<const AnimationController> animationController;
    EditorTimelineEdit timeline;
};

/// @brief Scene View で最後にクリックした三角形のワールド座標と幾何法線
struct EditorSceneViewSurface final
{
    math::float3 position;
    math::float3 normal;
};

/// @brief Build の表示用 Snapshot。View / Span は draw の間だけ Host から借用する
/// 選択 Target は独立した所有値で、UI 変更は Action にして返す。Process / FileSystem は操作しない
struct EditorBuildContext final
{
    std::span<const GameBuildPlatform> platforms;
    GameBuildTarget selectedTarget;
    bool canBuild = false;
    bool isBuilding = false;
    bool isConfiguringWorkspace = false;
    bool canCancel = false;
    bool canRun = false;
    bool isApplicationRunning = false;
    bool isLogTruncated = false;
    std::string_view statusText;
    std::string_view logText;
    std::string_view outputDirectory;
    std::string_view startupScene;
    std::optional<std::uint32_t> exitCode;
    const GameAppSettings *appSettings = nullptr;
    std::string_view defaultWindowTitle;
    std::string_view defaultExecutableName;
    bool canEditAppSettings = false;
    // 一覧は draw 中だけ借用する。Host は内容の更新ごとに世代を進める
    const AssetPackagePlan *assetPlan = nullptr;
    bool isAssetPlanBusy = false;
    std::string_view assetPlanError;
    bool canRefreshAssetPlan = false;
    std::uint64_t assetPlanRevision = 0;
};

/// @brief IDE / Script 操作の表示値。Source の解決や外部 Process 操作は Host へ要求する
struct EditorScriptContext final
{
    bool canOpenIde = false;
    bool canEditSource = false;
    bool canBuild = false;
    bool canDebugPlay = false;
    bool canCancel = false;
    bool isBusy = false;
    bool isWaitingForDebugger = false;
    bool isDebuggerAttached = false;
    std::span<const GameScriptDiagnostic> diagnostics;
    std::uint32_t processId = 0;
    std::string_view statusText;
    std::span<const std::string> logHistory;
    std::uint64_t droppedLogs = 0;
    GameBuildConfiguration configuration = GameBuildConfiguration::Development;
    bool canSelectConfiguration = false;
    bool isBuildRequired = false;
    bool canCreate = false;
};

/// @brief Scene View の画像と同じ Camera 行列。Main Thread の UI 構築中だけ読む
struct EditorSceneViewCamera final
{
    math::float4x4 view;
    math::float4x4 projection;
};

/// @brief 選択中 Object のギズモ表示・編集用の値。Object ID は draw の間だけ Host から借用する
struct EditorSceneViewSelection final
{
    std::string_view objectId;
    math::float4x4 world;
    math::float4x4 parentWorld;
    math::floatTransform local;
    math::floatQuaternion worldRotation;
};

/// @brief Scene View の Camera 原点・視錐台。Object ID は draw の間だけ借用する
struct EditorSceneViewCameraMarker final
{
    math::float3 position;
    std::string_view objectId;
    // Near の左下、右下、右上、左上に続けて Far を同じ順で並べる
    std::optional<std::array<math::float3, 8>> frustumCorners;
};

/// @brief Effect Editor が所有する未保存の設定と独立したプレビュー時刻
struct EditorEffectPreview final
{
    std::vector<EffectEmitterDesc> emitters;
    // Emitter ごとの周期に折り返す前の共通時刻
    double ageSeconds = 0.0;
    bool hasParticles = false;
    float orbitYawRadians = 0.0f;
    float orbitPitchRadians = 0.0f;
    float orbitDistanceScale = 1.0f;
    EffectPreviewSettings settings{.bloom = 0.6f};
    std::uint32_t seed = 0;
    std::vector<std::uint32_t> hiddenNodes;
    std::uint32_t soloNode = 0;
    std::uint64_t playbackKey = 1;
    // プレビューの試聴だけに使用する。自動再生で音が出ないよう初期状態は無効
    bool playAudio = false;
    bool isPlaying = false;
    double audioLoopStart = 0.0;
    double audioLoopEnd = 0.0;
    // スクリプトの上書きと同じ経路を単独再生から検証する。Asset には保存しない
    std::vector<std::pair<std::string, float>> parameters;
};

/// @brief Game View 専用の設定。編集中の数値は適用するまで投影や入力に使わない
struct GameDisplayPreview final
{
    DisplaySettings active;
    DisplaySettings draft;
    std::uint64_t scriptRevision = 0;
};

/// @brief 呼出側所有の下書きだけを変更する。OS の画面モードは変更しない
void draw_display_settings(EditorLanguage a_language, DisplaySettings &a_value);
/// @brief プレビューへ適用、またはビルド設定へ戻す
void draw_game_display_preview(EditorLanguage a_language, GameDisplayPreview &a_preview, const DisplaySettings &a_saved);

/// @brief 一つのプロジェクトで共有するモジュール入出力欄。未保存のスタックとは独立させる
struct EffectModuleLibrary final
{
    std::array<char, 72> name{};
    std::string message;
    std::function<Result<void>(std::string_view, std::span<const EffectModule>)> save;
    std::function<Result<std::vector<EffectModule>>(std::string_view)> load;
};

/// @brief Play の表示専用配列で一つの Scene 実体が占める範囲。先頭の Scene が環境を提供する
struct EditorPlayGroup final
{
    std::uint64_t ticket;
    std::string name;
    std::size_t first;
    std::size_t count;
};

/// @brief Host が UI の構築中だけ渡す表示値。Texture ID は Native Descriptor ではなく論理参照
struct EditorUiContext final
{
    // Project 未選択でも File Menu を提供し、Scene に属する操作は抑止する
    bool isProjectOpen = true;
    bool canOpenProject = true;
    std::uint64_t sceneTextureId = 0;
    bool hasSceneGBuffer = false;
    bool usesSceneMeshShader = false;
    std::uint64_t gameTextureId = 0;
    float displayWidth = 1280;
    float displayHeight = 720;
    std::string_view errorText;
    std::string_view noticeText;
    bool isSceneViewEnabled = true;
    // Editor の表示 Camera だけを切り替え、保存 Scene / 実行 World の Camera は変更しない
    std::optional<math::floatTransform> sceneViewCamera;
    // 停止中の Game View が使う Camera。draw の間だけ借用する
    std::string_view gameViewCameraId;
    math::floatTransform sceneCameraTransform{{0, 0, 3}};
    std::optional<EditorSceneViewCamera> sceneViewDebugCamera;
    std::optional<EditorSceneViewSurface> lastSurface;
    std::optional<EditorSceneViewSelection> sceneViewSelection;
    std::span<const EditorSceneViewCameraMarker> sceneViewCameraMarkers;
    // true の間は背景操作を抑止し、未保存確認の選択を一度だけ返す
    bool isUnsavedConfirmationRequested = false;
    std::span<const std::pair<std::string, std::string>> sceneRecoveries;
    bool hasUnsavedSceneChanges = false;
    bool hasUnsavedInputChanges = false;
    bool hasUnsavedEffectChanges = false;
    // Metadata は別 Process から受け取った所有値を draw 中だけ借用する
    std::span<const ScriptTypeDescriptor> scriptTypes;
    std::span<const EditorAsset> scriptSources;
    bool canPlay = false;
    bool isPlaying = false;
    bool isPlayBusy = false;
    bool canStop = false;
    std::uint64_t playSessionId = 0;
    // Play の設定表示は編集正本と分離し、確認済みの変更だけを反映する
    const SceneDescriptor *playScene = nullptr;
    std::span<const EditorPlayGroup> playGroups;
    std::span<const std::optional<std::size_t>> playParents;
    std::optional<std::string_view> playSelection;
    bool isMainCameraMissing = false;
    bool hasUnavailableIbl = false;
    EditorBuildContext build;
    // 保存済み File の Build は編集正本を破棄しないため、通常の Discard と文言を分ける
    bool isBuildConfirmationRequested = false;
    EditorScriptContext script;
    EditorLanguage language = EditorLanguage::English;
    bool hasAssetBrowser = false;
    Path assetContentRoot;
    std::span<const EditorAssetTrashEntry> assetTrash;
    bool canManageAssets = false;
    bool isEditingPrefab = false;
    std::span<const EditorDocumentLocation> prefabTrail;
    // Clipboard の Asset ID を他の Project へ誤適用しないようにする
    std::string_view projectFile;
    float reservedBottomHeight = 0;
    std::span<const EditorAssetFolder> assetFolders;
    // Asset Catalog と同じ Asset ID 順で保持する
    std::span<const TextureAsset> textures;
    std::span<const MaterialAsset> materialAssets;
    bool isPreviewingMaterial = false;
    std::span<const EditorMaterialChoice> materials;
    std::span<const ModelAsset> models;
    std::span<const AnimationClipDesc> selectedModelClips;
    // draw 中だけ Play の実際の Pose を参照する。UI の試験入力は Play に送らない
    const SceneRenderSnapshot *playRender = nullptr;
    std::span<const SkeletalJointDesc> selectedModelJoints;
    std::shared_ptr<const EditorRetargetData> retarget;
    std::span<const EditorScriptReferenceChoice> scriptReferences;
    std::span<const DataTableAsset> dataTables;
    std::span<const AudioAsset> audioClips;
    // 編集を開くときだけ Host が同期取得する。毎 Frame 全音源を展開しない
    std::function<Result<std::uint64_t>(const AudioAsset &)> audioFrameCount;
    std::span<const EffectAsset> effects;
    EffectModuleLibrary *effectLibrary = nullptr;
    std::uint64_t effectTextureId = 0;
    // FrameGraph のプレビュー描画先と同じ比率を使う。未指定なら Client Area に合わせる
    float effectTextureAspectRatio = 0.0f;
    const EditorScriptRemovalView *scriptRemoval = nullptr;
    // GPU / Window の実装型を UI へ渡さず、Graphics Tab が表示される間だけ Host の Control を描く
    std::function<Result<void>()> drawGraphicsPreferences;
    GameDisplayPreview *gameDisplay = nullptr;
    // Project の入出力と編集中の設定は Host が所有する
    std::function<void()> drawInputPreferences;
    // 別の Scene で作成した Controller も選択できるよう、Host が走査した一覧を描画中だけ借用する
    std::span<const std::shared_ptr<const AnimationController>> animationControllers;
    // シーンの変更または再生成時だけ呼ぶ。Host の一覧への参照は描画を越えて保持しない
    std::function<Result<std::shared_ptr<const ModelResource>>(std::string_view)> navigationModel;

    /// @brief 表示言語だけを切り替える。ImGui の ID 付き Label には共通の ID を指定する
    [[nodiscard]] const char *text(const char *a_english, const char *a_japanese) const noexcept
    {
        return editor_text(language, a_english, a_japanese);
    }
};

/// @brief 直前の UI 描画で表示された View の画像
struct EditorViewVisibility final
{
    bool isSceneVisible = false;
    bool isGameVisible = false;
    bool showSceneGizmos = true;
    bool isSceneWireframe = false;
    bool showSceneBones = false;
    bool showSceneShadowAtlas = false;
    SceneDisplay sceneDisplay = SceneDisplay::Lit;
};

/// @brief ImGui の Panel と入力中の表示値を所有する。Scene や Preview World は変更しない
/// Host が Main Thread で所有し、Current な ImGui Context 内の build_frame から draw を呼ぶ
class EditorUi final
{
    struct CreateToken final
    {
    };

  public:
    /// @brief Factory だけが未編集状態を構築する
    explicit EditorUi(CreateToken) noexcept;
    /// @brief Scene に依存しない UI 状態を生成する
    [[nodiscard]] static Result<std::unique_ptr<EditorUi>> create();
    /// @brief 入力中の編集 Buffer を解放する。ImGui Context より先に破棄する必要はない
    ~EditorUi();
    /// @brief 編集セッションの複製を禁止する
    EditorUi(const EditorUi &) = delete;
    /// @brief 編集セッションの複製を禁止する
    EditorUi &operator=(const EditorUi &) = delete;
    /// @brief 所有値の要求だけを返す。Document の次の変更より前に、この借用を終える
    [[nodiscard]] Result<std::vector<EditorAction>> draw(const SceneDocument &a_document,
                                                         const EditorUiContext &a_context);
    /// @brief 未選択時は nullptr を受け、仮 Document を作らず空の Editor と Project を開く操作を表示する
    /// Document / Context は呼出中だけ借用する。Current な ImGui Context と Main Thread を必要とする
    [[nodiscard]] Result<std::vector<EditorAction>> draw(const SceneDocument *a_document,
                                                         const EditorUiContext &a_context);
    /// @brief 同じ Frame で描画が必要な View を Main Thread に返す
    [[nodiscard]] EditorViewVisibility view_visibility() const noexcept;
    /// @brief 表示中の Effect Editor のプレビューを Main Thread で借用する。寿命は次の draw または reset まで
    [[nodiscard]] const EditorEffectPreview *effect_preview() const noexcept;
    /// @brief Preview に Object ID の収集が必要なフレームだけ true を返す
    [[nodiscard]] bool has_animation_preview() const noexcept;
    /// @brief Preview World を変更せず、編集中の描画結果の姿勢だけを置き換える
    void apply_animation_preview(SceneRenderSnapshot &a_snapshot) const noexcept;
    /// @brief 非表示の Effect を含め、最後に保存した値と異なる下書きの有無を返す
    [[nodiscard]] bool has_unsaved_effect() const noexcept;
    /// @brief Main Thread で保存候補を複製し、元の入力を保持する
    [[nodiscard]] Result<EffectAsset> effect_to_save() const;
    /// @brief 再読込した正本が下書きの保存基準と一致するかを調べる
    [[nodiscard]] bool matches_effect_baseline(const EffectAsset &a_current) const noexcept;
    /// @brief 公開成功後に保存した時点の値だけを基準にする
    void accept_saved_effect(EffectAsset a_saved) noexcept;
    /// @brief Project 切替時だけ同じ Path の入力を含めて破棄する
    void reset_project() noexcept;
    /// @brief 直前の draw で Game View が Play 入力を受け取れると判定したか返す。Main Thread 専用
    [[nodiscard]] bool is_game_input_captured() const noexcept;
    /// @brief Game View に対する正規化された左上基準のマウス位置を返す。Main Thread 専用
    [[nodiscard]] std::optional<math::float2> game_view_pointer() const noexcept;
    /// @brief Native の押下座標を直前に表示した画像内の座標へ変換する。Main Thread 専用
    [[nodiscard]] std::optional<math::float2> game_view_pointer_press(math::float2 a_clientPosition) const noexcept;
    /// @brief 入力 Buffer と確認応答を再同期し、次の操作・確認を受け付ける状態へ戻す
    /// Context 外から呼べる。表示中 Popup の回収は次の draw で行う
    void reset() noexcept;

  private:
    struct State;
    std::unique_ptr<State> m_state;
};
} // namespace cue

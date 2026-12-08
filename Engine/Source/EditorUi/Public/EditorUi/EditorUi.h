#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <Assets/DataTable.h>
#include <Editor/EditorApplication.h>
#include <EditorUi/EditorAssets.h>
#include <EditorUi/EditorLanguage.h>
#include <Foundation/Result.h>
#include <Math/Transform.h>
#include <Math/Vector2.h>
#include <ProjectBuild/BuildTarget.h>
#include <ScriptData/ScriptData.h>

namespace cue
{
/// @brief UI が要求する操作。Native Dialog / World / FileSystem の実行は Host と Editor が担当する
enum class EditorActionKind
{
    OpenProject,
    NewScene,
    OpenScene,
    SaveScene,
    SaveSceneAs,
    AddCube,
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
    Exit,
    ConfirmSaveChanges,
    ConfirmDiscardChanges,
    CancelDocumentChange,
    ReloadScripts,
    Play,
    Stop,
    AddScript,
    RemoveScript,
    MoveScriptUp,
    MoveScriptDown,
    SetScriptEnabled,
    SetScriptProperty,
    SetGameBuildTarget,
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
    OpenAssetScene,
    InspectScriptRemoval,
    ConfirmScriptRemoval,
    CancelScriptRemoval,
    ImportTexture,
    ImportDataTable,
    SetMaterial,
    ImportModel,
    AddAssetModel,
    AddComponent,
    RemoveComponent,
    SetComponentValues,
    ResetScriptValues,
    PasteScriptValues,
    PickSceneObject,
};

/// @brief UI の借用が終わった後に適用できる所有値の操作要求
struct EditorAction final
{
    EditorActionKind kind = EditorActionKind::SelectObject;
    // PickSceneObject では画像上の Camera 候補を表す。候補がない場合は空
    std::string objectId;
    math::floatTransform transform;
    std::string scriptTypeId;
    std::string scriptInstanceId;
    ScriptPropertyValue property;
    bool isEnabled = true;
    GameBuildTarget buildTarget;
    // Play 用 Game DLL の構成。製品アプリの Build Target とは独立して選ぶ
    GameBuildConfiguration gameConfiguration = GameBuildConfiguration::Development;
    std::string scriptName;
    EditorLanguage language = EditorLanguage::English;
    Path assetPath;
    std::string tableNamesAssetId;
    // 空は既定 Material へ戻す
    std::string materialAssetId;
    std::string objectName;
    // 空は Scene のルートへ移動する
    std::string parentObjectId;
    EditorComponentKind component{};
    editorComponentValues componentValues;
    std::vector<ScriptPropertyValue> scriptValues;
    // 左下 (-1, -1)・右上 (1, 1) を基準とする Scene View 画像の押下位置
    math::float2 scenePickNdc;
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
    std::uint32_t processId = 0;
    std::string_view statusText;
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

/// @brief Host が UI の構築中だけ渡す表示値。Texture ID は Native Descriptor ではなく論理参照
struct EditorUiContext final
{
    // Project 未選択でも File Menu を提供し、Scene に属する操作は抑止する
    bool isProjectOpen = true;
    bool canOpenProject = true;
    std::uint64_t sceneTextureId = 0;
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
    std::optional<EditorSceneViewSelection> sceneViewSelection;
    std::span<const EditorSceneViewCameraMarker> sceneViewCameraMarkers;
    // true の間は背景操作を抑止し、未保存確認の選択を一度だけ返す
    bool isUnsavedConfirmationRequested = false;
    bool hasUnsavedSceneChanges = false;
    bool hasUnsavedInputChanges = false;
    // Metadata は別 Process から受け取った所有値を draw 中だけ借用する
    std::span<const ScriptTypeDescriptor> scriptTypes;
    bool canPlay = false;
    bool isPlaying = false;
    bool isPlayBusy = false;
    bool canStop = false;
    std::uint64_t playSessionId = 0;
    // Play の設定表示は編集正本と分離し、確認済みの変更だけを反映する
    const SceneDescriptor *playScene = nullptr;
    EditorBuildContext build;
    // 保存済み File の Build は編集正本を破棄しないため、通常の Discard と文言を分ける
    bool isBuildConfirmationRequested = false;
    EditorScriptContext script;
    EditorLanguage language = EditorLanguage::English;
    bool hasAssetBrowser = false;
    bool canManageAssets = false;
    // Clipboard の Asset ID を他の Project へ誤適用しないようにする
    std::string_view projectFile;
    float reservedBottomHeight = 0;
    std::span<const EditorAssetFolder> assetFolders;
    std::span<const EditorMaterialChoice> materials;
    std::span<const EditorScriptReferenceChoice> scriptReferences;
    std::span<const DataTableAsset> dataTables;
    const EditorScriptRemovalView *scriptRemoval = nullptr;
    // GPU / Window の実装型を UI へ渡さず、Graphics Tab が表示される間だけ Host の Control を描く
    std::function<Result<void>()> drawGraphicsPreferences;
    // Project の入出力と編集中の設定は Host が所有する
    std::function<void()> drawInputPreferences;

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
    /// @brief 直前の draw で Game View が Play 入力を受け取れると判定したか返す。Main Thread 専用
    [[nodiscard]] bool is_game_input_captured() const noexcept;
    /// @brief 入力 Buffer と確認応答を再同期し、次の操作・確認を受け付ける状態へ戻す
    /// Context 外から呼べる。表示中 Popup の回収は次の draw で行う
    void reset() noexcept;

  private:
    struct State;
    std::unique_ptr<State> m_state;
};
} // namespace cue

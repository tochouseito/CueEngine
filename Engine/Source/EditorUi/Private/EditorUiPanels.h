#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <imgui.h>

#include <Assets/MaterialGraph.h>
#include <Editor/SceneDocument.h>
#include <EditorUi/EditorUi.h>
#include <Navigation/Navigation.h>
#include <Runtime/Components/SplineComponent.h>
#include <SceneRuntime/TimelinePlayer.h>

namespace cue
{
inline constexpr char k_hierarchyDragType[] = "CUE_HIERARCHY_OBJECT";
inline constexpr char k_assetReferenceDragType[] = "CUE_ASSET_REFERENCE";

/// @brief 借用中の永続 ID を Widget の親にし、対象を切り替えたときに Popup を共有しない
class EditorIdScope final
{
  public:
    /// @brief 現在描いている項目の ID を積む
    explicit EditorIdScope(const char *a_id) { ImGui::PushID(a_id); }
    /// @brief 操作値の確保に失敗しても親 ID に戻す
    ~EditorIdScope() { ImGui::PopID(); }
};

/// @brief 大文字小文字を無視する ASCII 検索と、UTF-8 の部分一致を各 Picker で共有する
[[nodiscard]] inline bool matches_editor_name(std::string_view a_name, std::string_view a_query) noexcept
{
    const auto lower = [](char a_value)
    {
        return a_value >= 'A' && a_value <= 'Z' ? a_value + ('a' - 'A') : a_value;
    };
    return a_query.empty() || !std::ranges::search(a_name, a_query, [&](char a_left, char a_right)
    {
        return lower(a_left) == lower(a_right);
    }).empty();
}

/// @brief Script Instance の設定だけを複写し、割当 ID や実行順は Clipboard に入れない
struct EditorScriptValues final
{
    std::string typeId;
    std::vector<ScriptPropertyValue> properties;
};

/// @brief 操作 Button と上下の余白に必要な高さを返す
[[nodiscard]] inline float editor_toolbar_height()
{
    const auto &style = ImGui::GetStyle();
    return (std::max)(style.WindowMinSize.y, ImGui::GetFrameHeight() + style.FramePadding.y * 2);
}

/// @brief WorkPos の次 Frame 確定を待たず、Menu と Toolbar の高さを予約する
[[nodiscard]] inline float editor_panel_top()
{
    const auto *viewport = ImGui::GetMainViewport();
    return viewport->Pos.y + ImGui::GetFrameHeight() + editor_toolbar_height();
}

namespace editor_icon
{
// EditorHost が UI Font に合成する Material Symbols Outlined の Code Point
inline constexpr std::string_view k_save = "\uE161";
inline constexpr std::string_view k_play = "\uE037";
inline constexpr std::string_view k_stop = "\uE047";
inline constexpr std::string_view k_debug = "\uE868";
inline constexpr std::string_view k_folder = "\uE2C7";
inline constexpr std::string_view k_file = "\uE24D";
inline constexpr std::string_view k_script = "\uE86F";
inline constexpr std::string_view k_scene = "\uE413";
inline constexpr std::string_view k_camera = "\uE04B";
inline constexpr std::string_view k_light = "\uE0F0";
inline constexpr std::string_view k_audio = "\uE405";
inline constexpr std::string_view k_effect = "\uE3E7";
inline constexpr std::string_view k_object = "\uE1BD";
inline constexpr std::string_view k_log = "\uE8EF";
} // namespace editor_icon

/// @brief Icon と Label を同じ行で表示し、Label の ### ID を維持する
[[nodiscard]] inline std::string editor_icon_label(std::string_view a_icon, std::string_view a_label)
{
    std::string label(a_icon);
    label += ' ';
    label += a_label;
    return label;
}

/// @brief 保存済みの Docking 配置を引き継ぐため、Hierarchy の表示名と従来の Window ID を分ける
[[nodiscard]] inline const char *hierarchy_panel_title(const EditorUiContext &a_context) noexcept
{
    return a_context.text("Hierarchy###Objects##EditorObjects", "ヒエラルキー###Objects##EditorObjects");
}

/// @brief Scene の正本から独立した入力 Buffer。Panel 構築中だけ Main Thread で使う
struct EditorUiState
{
    // Popup を開いた時点の差分を保ち、別の選択・編集の行番号として使い回さない
    PrefabOverrides prefabOverrides;
    std::optional<PrefabEdit> pendingPrefabEdit;
    std::string prefabError;
    std::string prefabSelection;
    // Window の位置は ImGui に任せ、閲覧先とファイル選択は Path で保持する
    Path assetFolder;
    Path selectedAsset;
    Path previewTable;
    Path editingMaterial;
    // 式ノードの位置は Material に保存し、マップ一覧の配置と関数の選択だけを UI に保持する
    std::array<ImVec2, 8> materialNodeOffsets{};
    std::uint32_t materialFunction = k_noMaterialInput;
    Path editingModelLod;
    std::shared_ptr<const EditorRetargetData> lastRetarget;
    AnimationRetarget retarget;
    bool isAnimationEditorVisible = false;
    std::vector<ModelLodLevel> modelLodLevels;
    std::array<float, 4> materialBaseColor{};
    MetallicRoughness materialMetallicRoughness;
    std::optional<std::string> baseColorTexture;
    std::optional<std::string> metallicRoughnessTexture;
    std::optional<MaterialAlpha> materialAlphaOverride;
    MaterialSurface materialSurface;
    bool isEditingPbrMaterial = false;
    Path editingAudioClip;
    std::uint64_t audioFrameCount = 0;
    std::string audioFrameError;
    std::uint64_t audioLoopStartFrame = 0;
    std::uint64_t audioLoopEndFrame = 0;
    /// @brief 保存済み Asset と試し再生を分け、Play World の入力を消費しない
    struct EffectEditorInput final
    {
        /// @brief 確定した編集単位で値を保持し、再生位置や Preview の設定は巻き戻さない
        struct Revision final
        {
            std::vector<EffectEmitterDesc> nodes;
            std::size_t selected = 0;
        };
        std::string assetId;
        Path source;
        EditorEffectPreview preview;
        std::vector<EffectEmitterDesc> savedEmitters;
        std::vector<Revision> history;
        std::size_t revision = 0;
        ImGuiID activeEdit = 0;
        std::vector<EffectEmitterDesc> clipboard;
        std::size_t selectedEmitter = 0;
        float timelineRange = 0.0f;
        float playbackSpeed = 1.0f;
        float loopStart = 0.0f;
        float loopEnd = 0.0f;
        float dragTime = 0.0f;
        float dragRange = 0.0f;
        bool isDraggingEnd = false;
        bool isScrubbing = false;
        bool isLoopingPreview = false;
        bool showFrames = false;
        bool hasEditorFocus = false;
        bool needsLayout = true;
        bool isOpen = false;
        bool isVisible = false;
        bool isPlaying = false;
        bool hasStarted = false;
        bool isOrbiting = false;
        std::string requestedAssetId;
    } effectEditor;
    std::array<char, 256> assetSearch{};
    std::optional<EditorAssetOperation> workspaceOperation;
    Path workspaceSource;
    std::array<char, 4096> workspaceDestination{};
    bool shouldOpenWorkspacePopup = false;
    std::array<char, 256> referenceSearch{};
    struct NavigationPreview final
    {
        std::string sceneId;
        std::string objectId;
        std::uint64_t revision = 0;
        bool isPlaying = false;
        bool restoredBake = false;
        std::vector<math::float3> edges;
        std::vector<math::float3> path;
        std::string error;
        bool generated = false;
    } navigationPreview;
    // Gizmo 操作中だけ編集案を所有し、確定時に一度だけ Document の履歴へ渡す
    struct SplineEdit final
    {
        enum class Handle
        {
            Point,
            Incoming,
            Outgoing
        };
        std::string objectId;
        std::size_t index = 0;
        Handle handle = Handle::Point;
        bool editPoints = true;
        std::uint64_t revision = 0;
        std::optional<SceneSplineDescriptor> draft;
        bool moved = false;

        // プレビューは表示専用。Scene の Transform や Undo 履歴には一切書き込まない
        struct Preview final
        {
            SplineComponent route;
            math::float4x4 world{};
            std::optional<SplineTravel> travel;
            double seconds{};
            double evaluatedSeconds{};
            bool running{};
            std::string lastMarker;
        } preview;
        std::string motionError;

        /// @brief 同じ選択中は距離表を再利用し、Inspector が閉じていても再生を進める
        void update_preview(const SceneSplineDescriptor &a_path, const EditorUiContext &a_context);

        /// @brief 制御点を選択した場合だけ Object の移動 Gizmo を経路に割り当てる
        [[nodiscard]] bool is_active() const noexcept
        {
            return editPoints && !objectId.empty();
        }
        /// @brief 端点や直線区間に接する側では未使用の接線を隠す
        [[nodiscard]] bool has_handle(const SceneSplineDescriptor &a_path, Handle a_handle) const;
        /// @brief Hermite の微分値も Bézier と共通のハンドル位置に換算する
        [[nodiscard]] math::float3 position(const SceneSplineDescriptor &a_path, Handle a_handle) const;
        /// @brief 選択中の点または接線だけを Local 空間で更新する
        void move_to(math::float3 a_position);
    } spline;
    std::string clipboardProject;
    std::optional<std::variant<editorComponentValues, EditorScriptValues>> componentClipboard;
    bool isAssetListVisible = false;
    bool isAssetBrowserVisible = true;
    bool hasInitializedLayout = false;
    EditorViewVisibility viewVisibility;
    enum class SceneGizmoMode { Translate, Rotate, Scale };
    bool showSceneGizmos = true;
    bool isSceneWireframe = false;
    bool showSceneBones = false;
    bool showSceneShadowAtlas = false;
    SceneDisplay sceneDisplay = SceneDisplay::Lit;
    bool isSceneGizmoLocal = false;
    SceneGizmoMode sceneGizmoMode = SceneGizmoMode::Translate;
    /// @brief 制御点の編集中も Object 用の回転・拡縮の選択を保持する
    [[nodiscard]] SceneGizmoMode gizmo_mode() const noexcept
    {
        return spline.is_active() ? SceneGizmoMode::Translate : sceneGizmoMode;
    }
    bool snapGizmo = false;
    std::array<float, 3> snapIncrements{0.25f, 15.0f, 0.1f};
    // ImGuizmo の Drag は Inspector の Scalar 入力と同じ Document Transaction を使う
    std::string gizmoObjectId;
    ImGuiID gizmoActiveId = 0;
    math::float3 gizmoStartScale;
    bool shouldReleaseGizmo = false;
    std::array<bool, 3> sceneToolbarMouseCapture{};
    /// @brief 描画画像を押した位置と Camera 候補を解放まで保持する
    struct ScenePickInput
    {
        ImGuiID activeId = 0;
        math::float2 ndc;
        std::string cameraObjectId;
        EditorSelectionMode selectionMode = EditorSelectionMode::Replace;
    } scenePick;
    bool wasGameViewPlaying = false;
    std::optional<math::float2> gameViewPointer;
    std::optional<std::array<float, 4>> gameViewClientRect;
    bool shouldResetLayout = false;
    bool isLogVisible = true;
    std::array<char, 128> consoleCommand{};
    std::string consoleResponse;
    bool shouldFocusLog = false;
    bool isPreferencesVisible = false;
    bool shouldFocusPreferences = false;
    bool isSceneLightingVisible = false;
    bool isAudioMixerVisible = false;
    /// @brief 編集用 World と独立した再生位置。履歴の適用後は永続 ID で選択を復元する
    struct TimelinePanel final
    {
        bool isVisible = false;
        std::string sceneId;
        std::string timelineId;
        std::string trackId;
        std::string eventId;
        std::uint64_t revision{};
        std::optional<TimelinePlayer> player;
        SplineComponent route;
        math::float4x4 translation = math::float4x4::identity();
        std::optional<math::float3> cursor;
        struct Drag final
        {
            double offset;
            double start;
        };
        std::optional<Drag> drag;
        bool loop = false;
        double speed = 1;
        std::string error;
    } timeline;
    bool hasScriptRemovalPopup = false;
    /// @brief Scene の切り替えや再読込で破棄する Hierarchy の一時入力
    struct HierarchyInput
    {
        const SceneDocument *document = nullptr;
        std::uint64_t revision = 0;
        std::string renameId;
        std::array<char, 257> name{};
        bool shouldFocusName = false;
        bool isRenamedNodeOpen = false;
        std::string deleteId;
        bool deleteSelection = false;
    } hierarchy;
    /// @brief Play 専用の入力 Buffer。Session / 選択の変更で破棄し、Document の編集 Transaction と共有しない
    struct PlayTransformInput
    {
        std::string objectId;
        std::uint64_t session = 0;
        math::floatTransform transform;
        math::floatTransform initial;
        math::float3 rotationDegrees;
        int activeField = -1;
        ImGuiID activeInputId = 0;
        bool hasEdit = false;
    } playTransform;
    std::string selectedId;
    std::uint64_t sourceRevision = 0;
    math::floatTransform transform;
    math::float3 rotationDegrees;
    int activeField = -1;
    ImGuiID activeInputId = 0;
    ImGuiID animationInputId = 0;
    float animationInputValue = 0.0f;
    bool hasEdit = false;
    bool needsSync = true;
    bool hasInvalidRotationInput = false;
    bool isBuildPanelVisible = false;
    struct GameUiEditorState
    {
        bool isVisible = false;
        int resolution = 0;
        // ドラッグ中は正本を動かさず、解放時の一回だけ履歴へ送る
        std::string objectId;
        std::uint64_t revision = 0;
        GameUiElement before;
        GameUiElement next;
        ImVec2 origin;
        ImVec2 parentSize;
        bool isResize = false;
    } gameUiEditor;
    bool shouldFocusBuildPanel = false;
    /// @brief 収録予定の検索条件と結果。Host の一覧は保持せず、同じ世代に限って行番号を再利用する
    struct AssetPackageInput
    {
        bool isVisible = false;
        bool shouldFocus = false;
        std::array<char, 256> search{};
        int filter = 0;
        bool hasResults = false;
        std::uint64_t revision = 0;
        EditorLanguage language = EditorLanguage::English;
        std::size_t entryCount = 0;
        std::size_t includedCount = 0;
        std::vector<std::size_t> matches;
        std::string selectedId;
        std::optional<std::size_t> selectedIndex;
    } assetPackage;
    /// @brief 保存済みの設定と独立した、ビルドパネルでの入力
    struct AppSettingsInput
    {
        std::array<char, k_maxGameAppWindowTitleBytes + 1> windowTitle{};
        std::array<char, k_maxGameAppExecutableNameBytes + 1> executableName{};
        DisplaySettings display;
        SceneResourceSettings sceneResources;
        int cpuCacheMiB = static_cast<int>(k_defaultGameAppCpuCacheMiB);
        int streamingMaxQueued = static_cast<int>(k_defaultGameAppStreamingQueue);
        int gpuTextureBudgetMiB = static_cast<int>(k_defaultGameAppGpuTextureMiB);
        int lightingMode = static_cast<int>(SceneLightingMode::Forward);
        bool useScreenEdgeLod = false;
        bool useBillboardLod = false;
        bool isVignetteEnabled = false;
        bool savedVignette = false;
        bool isInitialized = false;
    } appSettingsInput;
    bool wasPlaying = false;
    std::array<char, 65> scriptName{};
    bool isScriptCreationRequested = false;
    bool shouldOpenScriptCreationPopup = false;
    bool shouldCloseScriptCreationPopup = false;
    bool needsScriptNameFocus = false;
};

/// @brief Action の確保失敗でも開いた Popup の Stack を戻す
class EditorPopupScope final
{
  public:
    /// @brief BeginPopup 成功後に生成する
    EditorPopupScope() = default;
    /// @brief 対応する Popup を閉じる
    ~EditorPopupScope()
    {
        ImGui::EndPopup();
    }
};

/// @brief Source 作成は Project があり、他の操作や確認が動いていない編集境界だけで要求する
[[nodiscard]] inline bool can_create_editor_script(const EditorUiContext &a_context) noexcept
{
    return a_context.isProjectOpen && a_context.script.canCreate && !a_context.isPlaying && !a_context.isPlayBusy &&
           !a_context.script.isBusy && !a_context.build.isBuilding && !a_context.build.isApplicationRunning &&
           !a_context.isUnsavedConfirmationRequested && !a_context.isBuildConfirmationRequested;
}

/// @brief 入力抑止の Stack を例外・早期 Return でも対応させる
class EditorDisabledScope final
{
  public:
    /// @brief 現在の Scope に限り入力を抑止する
    explicit EditorDisabledScope(bool a_isDisabled)
    {
        ImGui::BeginDisabled(a_isDisabled);
    }
    /// @brief BeginDisabled に対応する Stack を戻す
    ~EditorDisabledScope()
    {
        ImGui::EndDisabled();
    }
};

/// @brief 例外時にも ImGui Window の Begin / End を対応させる
class PanelScope final
{
  public:
    /// @brief Panel を開始し、折り畳み等による内容描画の要否を保持する
    explicit PanelScope(const char *a_name, ImGuiWindowFlags a_flags = 0, bool *a_isOpen = nullptr)
        : m_isVisible(ImGui::Begin(a_name, a_isOpen, a_flags))
    {
        // 保存済みの旧 Layout でも Menu / Status を覆わせない。別 Viewport の Panel は動かさない
        if (!(a_flags & ImGuiWindowFlags_NoDocking) && !ImGui::IsWindowDocked() &&
            ImGui::GetWindowViewport() == ImGui::GetMainViewport())
        {
            const auto *viewport = ImGui::GetMainViewport();
            auto position = ImGui::GetWindowPos();
            const float top = editor_panel_top();
            const float bottom = viewport->Pos.y + viewport->Size.y - (ImGui::GetFrameHeight() + 6);
            const float minimumHeight = ImGui::GetStyle().WindowMinSize.y;
            const float boundedY = std::clamp(position.y, top, (std::max)(top, bottom - minimumHeight));
            if (position.y != boundedY)
            {
                position.y = boundedY;
                ImGui::SetWindowPos(position);
            }
            const auto size = ImGui::GetWindowSize();
            const float maximumHeight = (std::max)(bottom - position.y, minimumHeight);
            if (size.y > maximumHeight)
            {
                ImGui::SetWindowSize({size.x, maximumHeight});
            }
        }
    }
    /// @brief Action の Allocation 失敗でも ImGui の Stack を残さない
    ~PanelScope()
    {
        ImGui::End();
    }
    /// @brief 内容を描画できるか返す
    [[nodiscard]] bool is_visible() const noexcept
    {
        return m_isVisible;
    }

  private:
    bool m_isVisible = false;
};

/// @brief 一つの操作要求を末尾へ追加する。ID と Transform は Snapshot の所有値へ移す
void emit_editor_action(std::vector<EditorAction> &a_actions, EditorActionKind a_kind, std::string_view a_objectId = {},
                        const math::floatTransform &a_transform = {});
/// @brief 編集中の入力を一つの操作として閉じ、別操作との順序を固定する
void finish_transform_input(EditorUiState &a_state, std::vector<EditorAction> &a_actions,
                            EditorActionKind a_kind = EditorActionKind::CommitTransformEdit);
/// @brief Inspector の項目名を左列に収め、同じ行の右列へ次の Widget を配置する
void draw_inspector_field_label(std::string_view a_label);
/// @brief 選択 Object に共有 Controller を適用、複製または新規作成する要求を発行する
void draw_controller_reference(const SceneDescriptor &a_scene, const SceneObjectDescriptor &a_object,
                               const EditorUiContext &a_context, EditorUiState &a_state,
                               std::vector<EditorAction> &a_actions);
/// @brief 移動設定の変更要求と現在の Scene から生成した NavMesh の平面図を構築する
void draw_navigation_inspector(const SceneObjectDescriptor &a_object, const SceneDescriptor &a_scene,
                               std::uint64_t a_revision, const EditorUiContext &a_context, EditorUiState &a_state,
                               std::vector<EditorAction> &a_actions, bool a_canEdit);
/// @brief 選択変更や Undo で失効した点やドラッグを破棄し、この Frame で借用する経路を返す
[[nodiscard]] const SceneSplineDescriptor *sync_spline_selection(const SceneObjectDescriptor *a_object,
                                                                 std::uint64_t a_revision, EditorUiState &a_state,
                                                                 std::vector<EditorAction> &a_actions);
/// @brief Inspector と Scene View で同じ制御点の選択と接線の編集を共有する
void draw_spline_inspector(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                           EditorUiState &a_state, std::vector<EditorAction> &a_actions, bool a_canEdit);
/// @brief 区間の分割と表示に共通の 3 次 Bézier 制御多角形を返す
[[nodiscard]] std::array<math::float3, 4> spline_controls(const math::SplineControlPoint &a_start,
                                                          const math::SplineControlPoint &a_end);
/// @brief 平行移動を除く World 変換から距離表を作り、Inspector と Timeline の距離基準を揃える
[[nodiscard]] Result<void> prepare_editor_spline(SplineComponent &a_route, const SceneSplineDescriptor &a_path,
                                                 const math::float4x4 &a_world);
/// @brief Scene の演出定義を編集し、ゲームに通知しない専用 Player で再生位置を更新する
void draw_scene_timeline(const SceneDocument &a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                         std::vector<EditorAction> &a_actions);
/// @brief 目盛と各 Track を描き、ドラッグ終了時だけ更新する定義を返す
[[nodiscard]] std::optional<SceneTimeline> draw_timeline_canvas(EditorUiState::TimelinePanel &a_panel);
/// @brief 数値入力を Enter で確定し、途中の文字列で Scene を更新しない
[[nodiscard]] bool edit_inspector_scalar(const char *a_label, const char *a_id, float &a_value);
/// @brief 変更を確定した三成分だけを所有値として呼出側へ戻す
[[nodiscard]] bool edit_inspector_vector(const char *a_label, const char *a_id, math::float3 &a_value);
enum class EditorValueOperation { None, Reset, Copy, Paste };
/// @brief Component メニューから一度だけ値操作を返す
EditorValueOperation draw_inspector_value_menu(const EditorUiContext &a_context, bool a_canEdit, bool a_canPaste);
/// @brief 検索候補と Drop の両方に同じ Object 制約を適用する
struct InspectorObjectFilter final
{
    std::string_view excludedId;
    bool requiresSpline = false;
};

/// @brief 名前検索と型検証済み Drop を共有し、選択が変わったときだけ永続 ID を更新する
[[nodiscard]] bool draw_inspector_reference(const char *a_widget, const char *a_empty, ScriptPropertyValue &a_value,
                                             ScriptAssetKind a_kind, std::span<const SceneObjectDescriptor> a_objects,
                                             const EditorUiContext &a_context, EditorUiState &a_state, bool a_canEdit,
                                             std::optional<TextureColorSpace> a_textureColorSpace = std::nullopt,
                                             InspectorObjectFilter a_filter = {});
/// @brief File / Edit と Keyboard Shortcut の要求を構築する
void draw_scene_menu(const SceneDocument *a_document, EditorUiState &a_state, std::vector<EditorAction> &a_actions,
                     const EditorUiContext &a_context, bool a_isInputEnabled);
/// @brief よく使う操作を一行にまとめ、Menu と同じ編集要求を返す
void draw_editor_toolbar(const SceneDocument *a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                         std::vector<EditorAction> &a_actions, bool a_isInputEnabled);
/// @brief Edit と Asset Browser で共有する Script 名入力を開始する
void request_script_creation(EditorUiState &a_state, std::vector<EditorAction> &a_actions);
/// @brief Hierarchy を描き、Document があれば Object の選択と操作要求を構築する
void draw_object_list(const SceneDocument *a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                      std::vector<EditorAction> &a_actions);
/// @brief 選択 Object の Transform 入力を所有 Buffer で編集する
void draw_transform_inspector(const SceneDocument &a_document, const SceneObjectDescriptor *a_object,
                              const EditorUiContext &a_context, EditorUiState &a_state,
                              std::vector<EditorAction> &a_actions);
/// @brief 型情報と保存値から Script の割当・設定を表示し、所有値の操作要求を返す
void draw_script_inspector(const SceneObjectDescriptor &a_object, std::span<const SceneObjectDescriptor> a_objects,
                           const EditorUiContext &a_context, EditorUiState &a_state,
                           std::vector<EditorAction> &a_actions, bool a_canEditValues);
/// @brief 読込済み Script 型から選び、同じ AddScript 操作要求を作る
void draw_script_type_choices(const SceneObjectDescriptor &a_object, const EditorUiContext &a_context,
                             std::vector<EditorAction> &a_actions);
/// @brief 編集用 Camera の画像を表示し、実際に画像が見えているか返す
[[nodiscard]] bool draw_scene_view(const EditorUiContext &a_context, EditorUiState &a_state,
                                   std::vector<EditorAction> &a_actions, bool a_isInputBlocked,
                                   const SceneSplineDescriptor *a_spline);
/// @brief ImGuizmo が所有する編集を確定または取り消し、Mouse Release まで新しい操作を抑止する
void finish_scene_gizmo(EditorUiState &a_state, std::vector<EditorAction> &a_actions, EditorActionKind a_kind);
/// @brief Game Camera の画像を表示し、画像の可視性と Play 入力の取得状態を返す
[[nodiscard]] bool draw_game_view(const EditorUiContext &a_context, bool a_focusOnPlay,
                                  std::optional<math::float2> &a_pointer,
                                  std::optional<std::array<float, 4>> &a_clientRect);
/// @brief 保存状態と回復可能な操作エラーを表示する
void draw_editor_status(const SceneDocument *a_document, const EditorUiContext &a_context, EditorUiState &a_state);
/// @brief Host から借用した通知・エラーを全文表示する
void draw_editor_log(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions);
/// @brief 対応対象の選択と Build 結果を表示し、Host が実行する所有値の要求を返す
void draw_build_panel(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions);
/// @brief 保存済みの収録予定と参照元を表示し、明示指定の変更を Host に要求する
void draw_asset_package_panel(const EditorUiContext &a_context, EditorUiState &a_state,
                              std::vector<EditorAction> &a_actions);
/// @brief 独立した Window で Folder とその直下の Asset を表示する
void draw_asset_browser(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions);

/// @brief Asset Browser と Object Inspector から同じ Material の編集用入力を開く
void begin_material_edit(const EditorUiContext &a_context, EditorUiState &a_state, const MaterialAsset &a_material,
                         std::vector<EditorAction> &a_actions);
/// @brief Effect アセットの下書きと独立したプレビューを開く
void begin_effect_edit(const EditorUiContext &a_context, EditorUiState &a_state, const EffectAsset &a_effect);
/// @brief 選択ノードの Module Stack と Graph を編集中の値へ反映する
void draw_effect_modules(const EditorUiContext &a_context, EffectEmitterDesc &a_emitter);
/// @brief Scene の編集状態と分離した Effect 専用 Window の入力を描く
void draw_effect_editor(const EditorUiContext &a_context, EditorUiState &a_state,
                        std::vector<EditorAction> &a_actions);
/// @brief Runtime と同じ正規化矩形を複数解像度で編集し、既存の選択・履歴に操作を渡す
void draw_game_ui_editor(const SceneDocument &a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                         std::vector<EditorAction> &a_actions);
/// @brief EffectComponent の選択と Drop を、同じ Catalog の型付き ID で解決する
[[nodiscard]] bool draw_effect_reference(const EditorUiContext &a_context, EditorUiState &a_state,
                                         std::string &a_assetId, bool a_canEdit);
/// @brief 画像を描画先と同じ縦横比で表示し、完全に Clip された場合は false を返す
[[nodiscard]] bool draw_editor_view_image(std::uint64_t a_textureId, float a_aspectRatio);
/// @brief Host の削除予定を表示し、確定または取消を一度返す
void draw_script_removal(const EditorUiContext &a_context, EditorUiState &a_state,
                         std::vector<EditorAction> &a_actions);
/// @brief Menu と Panel で同じ登録一覧を使い、未完了の Target Draft から Build 要求を作らない
[[nodiscard]] bool has_game_build_target(const EditorBuildContext &a_build) noexcept;

/// @brief 初回表示の Panel を現在の Client Area に収める
inline void set_initial_panel(float a_x, float a_y, float a_width, float a_height)
{
    ImGui::SetNextWindowPos({a_x, a_y}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({a_width, a_height}, ImGuiCond_FirstUseEver);
}
} // namespace cue

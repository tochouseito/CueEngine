#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <utility>

#include <Math/Scalar.h>

namespace cue
{
namespace
{
/// @brief 例外時にも開いた Menu の Stack を閉じる
class MenuScope final
{
  public:
    /// @brief BeginMenu 成功後にのみ生成する
    MenuScope() = default;
    /// @brief 開いている Menu を閉じる
    ~MenuScope()
    {
        ImGui::EndMenu();
    }
};
/// @brief Main Menu Bar の Stack を失敗経路でも閉じる
class MenuBarScope final
{
  public:
    /// @brief BeginMainMenuBar 成功後にのみ生成する
    MenuBarScope() = default;
    /// @brief 開いている Menu Bar を閉じる
    ~MenuBarScope()
    {
        ImGui::EndMainMenuBar();
    }
};

/// @brief 選択要求の所有値確保に失敗しても、開いた Combo の Stack を戻す
class ComboScope final
{
  public:
    /// @brief BeginCombo 成功後の Scope だけを受け持つ
    ComboScope() = default;
    /// @brief 選択用の Popup を閉じる
    ~ComboScope()
    {
        ImGui::EndCombo();
    }
};

/// @brief Cubemap の永続参照と表示調整を一回の Scene 編集要求にまとめる
void draw_scene_skybox(const SceneDescriptor &a_scene, const EditorUiContext &a_context,
                       std::vector<EditorAction> &a_actions)
{
    auto skybox = a_scene.skybox;
    const auto selected = std::ranges::find_if(a_context.textures, [&](const TextureAsset &a_asset)
    {
        return skybox && a_asset.isCube && a_asset.assetId == skybox->textureAssetId;
    });
    const auto preview = selected != a_context.textures.end()
        ? selected->source.filename()
        : std::string(skybox ? a_context.text("Missing Cubemap", "Cubemap 欠落") : a_context.text("None", "なし"));
    ImGui::SeparatorText("SkyBox");
    draw_inspector_field_label("Cubemap");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##SkyboxCubemap", preview.c_str()))
    {
        const ComboScope combo;
        if (ImGui::Selectable(a_context.text("None", "なし"), !skybox))
        {
            skybox.reset();
        }
        for (const auto &asset : a_context.textures)
        {
            if (!asset.isCube)
            {
                continue;
            }
            const EditorIdScope id(asset.assetId.c_str());
            if (ImGui::Selectable(asset.source.filename().c_str(), skybox && skybox->textureAssetId == asset.assetId))
            {
                if (!skybox)
                {
                    skybox.emplace();
                }
                if (skybox->textureAssetId != asset.assetId)
                {
                    skybox->textureAssetId = asset.assetId;
                    skybox->cookedDiffuseIbl.reset();
                    skybox->hasCookedSpecularIbl = false;
                }
            }
        }
    }
    if (skybox)
    {
        auto degrees = math::radians_to_degrees(skybox->rotationRadians);
        if (edit_inspector_scalar(a_context.text("Rotation (deg)", "回転（度）"), "##SkyboxRotation", degrees))
        {
            skybox->rotationRadians = math::degrees_to_radians(degrees);
        }
        auto intensity = skybox->intensity;
        if (edit_inspector_scalar(a_context.text("Intensity", "強度"), "##SkyboxIntensity", intensity))
        {
            skybox->intensity = intensity;
        }
        draw_inspector_field_label(a_context.text("Diffuse IBL", "拡散 IBL"));
        ImGui::Checkbox("##DiffuseIbl", &skybox->isDiffuseIblEnabled);
        ImGui::SetItemTooltip("%s", a_context.text("Lights surfaces with the selected HDR Cubemap.",
                                                   "選択中の HDR Cubemap で面を照らします。"));
        if (skybox->isDiffuseIblEnabled)
        {
            auto iblIntensity = skybox->diffuseIblIntensity;
            if (edit_inspector_scalar(a_context.text("IBL Intensity", "IBL 強度"), "##DiffuseIblIntensity",
                                      iblIntensity))
            {
                skybox->diffuseIblIntensity = iblIntensity;
            }
        }
        else
        {
            skybox->cookedDiffuseIbl.reset();
        }
        draw_inspector_field_label(a_context.text("Specular IBL", "鏡面 IBL"));
        ImGui::Checkbox("##SpecularIbl", &skybox->isSpecularIblEnabled);
        ImGui::SetItemTooltip("%s", a_context.text("HDR Cubemap reflections on PBR materials.",
                                                   "HDR Cubemap を PBR マテリアルに映します。"));
        if (skybox->isSpecularIblEnabled)
        {
            auto specularIntensity = skybox->specularIblIntensity;
            if (edit_inspector_scalar(a_context.text("Reflection Intensity", "反射強度"), "##SpecularIblIntensity",
                                      specularIntensity))
            {
                skybox->specularIblIntensity = specularIntensity;
            }
        }
    }
    if (skybox != a_scene.skybox)
    {
        emit_editor_action(a_actions, EditorActionKind::SetSceneSkybox);
        a_actions.back().skybox = std::move(skybox);
    }
}

/// @brief 音量とミュートは独立して保存し、循環する出力先を選べないようにする
void draw_audio_mixer(const SceneDocument &a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                      std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    ImGui::SetNextWindowSize({420.0f, 330.0f}, ImGuiCond_FirstUseEver);
    const PanelScope panel(a_context.text("Audio Mixer###AudioMixer", "オーディオミキサー###AudioMixer"),
                           ImGuiWindowFlags_None, &a_state.isAudioMixerVisible);
    if (!panel.is_visible())
    {
        return;
    }
    const EditorDisabledScope disabled(!a_canEdit);
    constexpr std::array names{"Master", "BGM", "SFX"};
    auto mixer = a_document.scene().descriptor().audioMixer;
    bool changed = false;
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        const EditorIdScope busId(names[i]);
        ImGui::SeparatorText(names[i]);
        draw_inspector_field_label(a_context.text("Volume", "音量"));
        changed |= ImGui::SliderFloat("##Gain", &mixer.gain[i], 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SameLine();
        changed |= ImGui::Checkbox(a_context.text("Mute", "消音"), &mixer.muted[i]);
        if (i != 0)
        {
            bool &toOther = i == 1 ? mixer.bgmToSfx : mixer.sfxToBgm;
            const bool fromOther = i == 1 ? mixer.sfxToBgm : mixer.bgmToSfx;
            draw_inspector_field_label(a_context.text("Output", "出力先"));
            const std::array routes{names[0], names[3 - i]};
            int route = toOther ? 1 : 0;
            if (ImGui::Combo("##Output", &route, routes.data(), fromOther ? 1 : 2))
            {
                toOther = route != 0;
                changed = true;
            }
        }
    }
    if (changed)
    {
        emit_editor_action(a_actions, EditorActionKind::SetAudioMixer);
        a_actions.back().audioMixer = mixer;
    }
}

/// @brief Scene の環境光を入力し、確認された値だけを Document の編集要求にする
void draw_scene_lighting(const SceneDocument &a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                         std::vector<EditorAction> &a_actions, bool a_canEdit)
{
    ImGui::SetNextWindowSize({420.0f, 350.0f}, ImGuiCond_FirstUseEver);
    const PanelScope panel(a_context.text("Scene Lighting###SceneLighting", "シーンの照明###SceneLighting"),
                           ImGuiWindowFlags_NoDocking, &a_state.isSceneLightingVisible);
    if (!panel.is_visible())
    {
        return;
    }

    const EditorDisabledScope disabled(!a_canEdit);
    const auto &current = a_document.scene().descriptor().ambientLight;
    bool hasOverride = current.has_value();
    draw_inspector_field_label(a_context.text("Override Ambient", "環境光を指定"));
    bool changed = ImGui::Checkbox("##OverrideAmbient", &hasOverride);
    auto ambient = current.value_or(SceneAmbientLightDescriptor{});
    if (hasOverride)
    {
        changed = edit_inspector_vector(a_context.text("Color (RGB)", "色（RGB）"), "##AmbientColor",
                                        ambient.color) || changed;
        changed = edit_inspector_scalar(a_context.text("Intensity", "強度"), "##AmbientIntensity",
                                        ambient.intensity) || changed;
    }
    if (changed)
    {
        emit_editor_action(a_actions, EditorActionKind::SetSceneAmbientLight);
        if (hasOverride)
        {
            a_actions.back().ambientLight = ambient;
        }
    }
    draw_scene_skybox(a_document.scene().descriptor(), a_context, a_actions);
}

/// @brief Host が所有する Game 構成を表示し、変更を所有 Action だけで要求する
void draw_game_configuration(const EditorUiContext &a_context, bool a_isInputEnabled, EditorUiState &a_state,
                             std::vector<EditorAction> &a_actions, float a_width)
{
    const bool canSelect = a_isInputEnabled && a_context.isProjectOpen && a_context.script.canSelectConfiguration &&
                           !a_context.isPlaying && !a_context.isPlayBusy && !a_context.script.isBusy &&
                           (!a_context.build.isBuilding || a_context.build.isConfiguringWorkspace) &&
                           !a_context.build.isApplicationRunning;
    EditorDisabledScope disabled(!canSelect);
    ImGui::SetNextItemWidth(a_width);
    const auto current = game_build_configuration_name(a_context.script.configuration);
    if (!ImGui::BeginCombo("##GameConfiguration",
                           current.empty() ? a_context.text("Select configuration", "構成を選択") : current.data()))
    {
        ImGui::SetItemTooltip("%s", a_context.text("Game configuration for Play", "再生するゲームの構成"));
        return;
    }
    ComboScope combo;
    constexpr std::array configurations{GameBuildConfiguration::Debug, GameBuildConfiguration::Development,
                                        GameBuildConfiguration::Release};
    for (const auto configuration : configurations)
    {
        const auto label = game_build_configuration_name(configuration);
        const bool isSelected = configuration == a_context.script.configuration;
        if (ImGui::Selectable(label.data(), isSelected) && !isSelected)
        {
            finish_transform_input(a_state, a_actions);
            EditorAction action;
            action.kind = EditorActionKind::SetGameConfiguration;
            action.gameConfiguration = configuration;
            a_actions.push_back(std::move(action));
        }
        if (isSelected)
        {
            ImGui::SetItemDefaultFocus();
        }
    }
}

/// @brief 編集用の Camera を永続 ID で選ぶ。Runtime の Main Camera は Play 側が管理する
void draw_game_view_camera(const SceneDocument *a_document, const EditorUiContext &a_context,
                           EditorUiState &a_state, std::vector<EditorAction> &a_actions, bool a_canSelect, float a_width)
{
    const auto *scene = a_document ? &a_document->scene() : nullptr;
    const auto *label = a_context.text("Select Main Camera", "メインカメラを選択");
    if (scene && !a_context.gameViewCameraId.empty())
    {
        const auto &objects = scene->descriptor().objects;
        const auto picked = std::ranges::find(objects, a_context.gameViewCameraId, &SceneObjectDescriptor::objectId);
        if (picked != objects.end() && picked->camera)
        {
            label = picked->name.c_str();
        }
    }
    EditorDisabledScope disabled(!a_canSelect);
    ImGui::SetNextItemWidth(a_width);
    if (!ImGui::BeginCombo("##GameViewCamera", label))
    {
        ImGui::SetItemTooltip("%s", a_context.text("Main camera for the stopped Game View",
                                                   "停止中のゲームビューに使うメインカメラ"));
        return;
    }
    ComboScope combo;
    const auto select = [&](std::string_view a_objectId)
    {
        finish_transform_input(a_state, a_actions);
        EditorAction action;
        action.kind = EditorActionKind::SetGameViewCamera;
        action.objectId = a_objectId;
        a_actions.push_back(std::move(action));
    };
    if (ImGui::Selectable(a_context.text("None", "なし###NoGameViewCamera"), a_context.gameViewCameraId.empty()))
    {
        select({});
    }
    if (scene)
    {
        for (const auto &object : scene->descriptor().objects)
        {
            if (!object.camera || !object.isActive)
            {
                continue;
            }
            // 同名 Camera でも Popup の項目と選択先を永続 ID で区別する
            ImGui::PushID(object.objectId.c_str());
            const bool isSelected = object.objectId == a_context.gameViewCameraId;
            const bool wasSelected = ImGui::Selectable(object.name.c_str(), isSelected);
            if (isSelected)
            {
                ImGui::SetItemDefaultFocus();
            }
            ImGui::PopID();
            if (wasSelected && !isSelected)
            {
                select(object.objectId);
            }
        }
    }
}

/// @brief Play の Button に塗りつぶした三角形を描く
[[nodiscard]] bool draw_play_button(const std::string &a_visibleLabel, const char *a_text, const char *a_id)
{
    constexpr ImVec4 k_playIconColor{0.38f, 0.82f, 0.47f, 1.0f};
    constexpr auto k_icon = editor_icon::k_play;
    const auto labelSize = ImGui::CalcTextSize(a_visibleLabel.c_str());
    const auto padding = ImGui::GetStyle().FramePadding;
    const bool wasPressed = ImGui::Button(a_id, {labelSize.x + padding.x * 2, labelSize.y + padding.y * 2});
    if (ImGui::IsItemVisible())
    {
        const auto rowMin = ImGui::GetItemRectMin();
        const auto rowMax = ImGui::GetItemRectMax();
        const ImVec2 position{rowMin.x + padding.x, rowMin.y + padding.y};
        // Icon Font の字幅を使い、塗りつぶし後も Button の幅と Label の位置を維持する
        const float iconWidth = ImGui::CalcTextSize(k_icon.data(), k_icon.data() + k_icon.size()).x;
        const ImVec2 center{position.x + iconWidth * 0.5f, position.y + labelSize.y * 0.5f};
        const float halfWidth = (std::min)(iconWidth * 0.42f, labelSize.y * 0.29f);
        const float halfHeight = labelSize.y * 0.34f;
        auto *drawList = ImGui::GetWindowDrawList();
        drawList->PushClipRect(rowMin, rowMax, true);
        drawList->AddTriangleFilled({center.x - halfWidth, center.y - halfHeight},
                                    {center.x + halfWidth, center.y},
                                    {center.x - halfWidth, center.y + halfHeight}, ImGui::GetColorU32(k_playIconColor));
        if (a_text)
        {
            const auto prefix = ImGui::CalcTextSize(a_visibleLabel.data(), a_visibleLabel.data() + k_icon.size() + 1);
            drawList->AddText({position.x + prefix.x, position.y}, ImGui::GetColorU32(ImGuiCol_Text), a_text);
        }
        drawList->PopClipRect();
    }
    return wasPressed;
}
} // namespace

void request_script_creation(EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    finish_transform_input(a_state, a_actions);
    a_state.scriptName.fill(0);
    a_state.isScriptCreationRequested = true;
    a_state.shouldOpenScriptCreationPopup = true;
    a_state.needsScriptNameFocus = true;
}

void draw_editor_toolbar(const SceneDocument *a_document, const EditorUiContext &a_context, EditorUiState &a_state,
                         std::vector<EditorAction> &a_actions, bool a_isInputEnabled)
{
    const auto *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos({viewport->Pos.x, viewport->Pos.y + ImGui::GetFrameHeight()});
    ImGui::SetNextWindowSize({(std::max)(a_context.displayWidth, 1.0f), editor_toolbar_height()});
    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {ImGui::GetStyle().ItemSpacing.x,
                                                    ImGui::GetStyle().FramePadding.y});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    PanelScope toolbar("EditorToolbar", ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
                                            ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleVar(2);
    if (!toolbar.is_visible())
    {
        return;
    }

    const bool hasProject = a_document && a_context.isProjectOpen;
    const bool isCompact = a_context.displayWidth < ImGui::GetFrameHeight() * 28;
    const auto visibleLabel = [isCompact](std::string_view a_icon, const char *a_title)
    {
        return isCompact ? std::string(a_icon) : editor_icon_label(a_icon, a_title);
    };
    // 表示言語と幅を変更しても Button の操作 ID が変わらないようにする
    const auto button = [&](std::string a_label, const char *a_title, const char *a_id,
                            EditorActionKind a_kind, bool a_isEnabled, const char *a_tooltip = nullptr)
    {
        EditorDisabledScope disabled(!a_isInputEnabled || !a_isEnabled);
        bool wasPressed = false;
        if (a_kind == EditorActionKind::Play)
        {
            wasPressed = draw_play_button(a_label, isCompact ? nullptr : a_title, a_id);
        }
        else
        {
            a_label += a_id;
            wasPressed = ImGui::Button(a_label.c_str());
        }
        if (wasPressed)
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, a_kind);
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip("%s", a_tooltip ? a_tooltip : a_title);
        }
    };
    const auto *saveTitle = a_context.text("Save", "保存");
    button(visibleLabel(editor_icon::k_save, saveTitle), saveTitle, "###ToolbarSave", EditorActionKind::SaveScene,
           hasProject && !a_context.isPlaying && !a_context.build.isBuilding,
           a_context.isEditingPrefab ? a_context.text("Save Prefab (Ctrl+S)", "Prefab を保存 (Ctrl+S)")
                                     : a_context.text("Save Scene (Ctrl+S)", "シーンを保存 (Ctrl+S)"));

    const auto *playbackTitle = a_context.isPlaying ? a_context.text("Stop", "停止") : a_context.text("Play", "再生");
    const auto *debugTitle = a_context.text("Debug Play", "デバッグ再生");
    auto playbackLabel = visibleLabel(a_context.isPlaying ? editor_icon::k_stop : editor_icon::k_play, playbackTitle);
    auto debugLabel = visibleLabel(editor_icon::k_debug, debugTitle);
    const auto &style = ImGui::GetStyle();
    const float buttonWidth = ImGui::CalcTextSize(playbackLabel.c_str()).x + ImGui::CalcTextSize(debugLabel.c_str()).x +
                              style.FramePadding.x * 4 + style.ItemSpacing.x * 2;
    const float comboWidth = ImGui::CalcTextSize("Development").x + ImGui::GetFrameHeight() + style.FramePadding.x * 2;
    ImGui::SameLine();
    // Play 一式は中央を基準とし、左側の Camera Combo と保存 Button が重なる場合だけずらす
    const bool hasGameView = a_context.gameTextureId != 0;
    const float minimumWidth = ImGui::GetFrameHeight();
    const float cameraSpacing = hasGameView ? style.ItemSpacing.x : 0.0f;
    const float comboSpace = ImGui::GetContentRegionAvail().x - buttonWidth - cameraSpacing;
    const float availableComboWidth = std::clamp(comboSpace - (hasGameView ? minimumWidth : 0.0f),
                                                minimumWidth, comboWidth);
    const float cameraWidth = hasGameView ? std::clamp(comboSpace - availableComboWidth, minimumWidth,
                                                       minimumWidth * 8.0f)
                                          : 0.0f;
    const float groupStart = (ImGui::GetWindowWidth() - buttonWidth - availableComboWidth) * 0.5f;
    ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(), groupStart - cameraWidth - cameraSpacing));
    if (hasGameView)
    {
        draw_game_view_camera(a_document, a_context, a_state, a_actions,
                              a_isInputEnabled && hasProject && !a_context.isPlaying && !a_context.isPlayBusy,
                              cameraWidth);
        ImGui::SameLine();
    }

    const auto *playTooltip = !a_context.isPlaying && a_context.script.isBuildRequired
                                  ? a_context.text("Build Scripts for the selected Game configuration before Play.",
                                                   "再生する前に、選択したゲーム構成のスクリプトをビルドしてください。")
                                  : nullptr;
    button(std::move(playbackLabel), playbackTitle, "###ToolbarPlayback",
           a_context.isPlaying ? EditorActionKind::Stop : EditorActionKind::Play,
           a_context.isPlaying ? a_context.canStop : hasProject && a_context.canPlay && !a_context.isPlayBusy,
           playTooltip);
    ImGui::SameLine();
    button(std::move(debugLabel), debugTitle, "###ToolbarDebugPlay", EditorActionKind::DebugPlay,
           hasProject && !a_context.isPlaying && !a_context.isPlayBusy && a_context.script.canDebugPlay);
    ImGui::SameLine();
    draw_game_configuration(a_context, a_isInputEnabled, a_state, a_actions, availableComboWidth);

    if (hasProject && a_context.script.isBuildRequired && !isCompact)
    {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", a_context.text("Build required", "ビルドが必要です"));
        ImGui::SetItemTooltip("%s", a_context.text("Build the selected configuration with Script > Build Scripts.",
                                                    "「スクリプト」→「スクリプトをビルド」で、選択した構成をビルドします。"));
    }
}

void draw_scene_menu(const SceneDocument *a_document, EditorUiState &a_state, std::vector<EditorAction> &a_actions,
                     const EditorUiContext &a_context, bool a_isInputEnabled)
{
    const bool canOpenProject = a_context.canOpenProject && !a_context.isPlaying && !a_context.isPlayBusy &&
                                !a_context.build.isBuilding && !a_context.build.isApplicationRunning &&
                                !a_context.script.isBusy;
    const auto request = [&](EditorActionKind a_kind)
    {
        finish_transform_input(a_state, a_actions);
        emit_editor_action(a_actions, a_kind);
    };
    if (ImGui::BeginMainMenuBar())
    {
        MenuBarScope menuBar;
        if (ImGui::BeginMenu(a_context.text("File", "ファイル###File"), !a_context.isPlaying))
        {
            MenuScope menu;
            if (ImGui::MenuItem(a_context.text("Open Project...", "プロジェクトを開く...###Open Project..."),
                                "Ctrl+Shift+O", false, canOpenProject))
                request(EditorActionKind::OpenProject);
            ImGui::Separator();
            const bool canEditScene = a_document && a_context.isProjectOpen && !a_context.isPlaying;
            if (ImGui::MenuItem(a_context.text("New Scene", "新規シーン###New Scene"), "Ctrl+N", false, canEditScene))
            {
                request(EditorActionKind::NewScene);
            }
            if (ImGui::MenuItem(a_context.text("Open Scene...", "シーンを開く...###Open Scene..."), "Ctrl+O", false,
                                canEditScene))
                request(EditorActionKind::OpenScene);
            if (!a_context.sceneRecoveries.empty() &&
                ImGui::BeginMenu(a_context.text("Scene Recovery", "シーンの復旧")))
            {
                MenuScope recovery;
                for (const auto &[slot, label] : a_context.sceneRecoveries)
                {
                    EditorIdScope id(slot.c_str());
                    if (ImGui::BeginMenu(label.c_str()))
                    {
                        MenuScope entry;
                        if (ImGui::MenuItem(a_context.text("Restore edits", "編集内容を復旧"), nullptr, false,
                                            canEditScene && (!a_context.hasUnsavedSceneChanges ||
                                                             a_document->revision() == 0) &&
                                                !a_context.build.isBuilding))
                        {
                            request(EditorActionKind::RestoreSceneRecovery);
                            a_actions.back().recoverySlot = slot;
                        }
                        if (ImGui::MenuItem(a_context.text("Discard Recovery Copy", "復旧用コピーを破棄")))
                        {
                            request(EditorActionKind::DiscardSceneRecovery);
                            a_actions.back().recoverySlot = slot;
                        }
                    }
                }
            }
            ImGui::Separator();
            const auto *saveLabel = a_document && a_document->is_prefab()
                ? a_context.text("Save Prefab###Save Scene", "Prefab を保存###Save Scene")
                : a_context.text("Save Scene", "シーンを保存###Save Scene");
            if (ImGui::MenuItem(saveLabel, "Ctrl+S", false,
                                canEditScene && !a_context.build.isBuilding))
                request(EditorActionKind::SaveScene);
            if (ImGui::MenuItem(a_context.text("Save Scene As...", "名前を付けてシーンを保存...###Save Scene As..."),
                                "Ctrl+Shift+S", false,
                                canEditScene && !a_document->is_prefab() && !a_context.build.isBuilding))
                request(EditorActionKind::SaveSceneAs);
            ImGui::Separator();
            if (ImGui::MenuItem(a_context.text("Exit", "終了###Exit")))
            {
                request(EditorActionKind::Exit);
            }
        }
        if (ImGui::BeginMenu(a_context.text("Edit", "編集###Edit")))
        {
            MenuScope menu;
            // 環境設定は Project 未選択でも開けるため、Scene に依存する操作だけを無効化する
            const bool canEditScene = a_document && a_context.isProjectOpen && !a_context.isPlaying;
            if (ImGui::MenuItem(a_context.text("Undo", "元に戻す###Undo"), "Ctrl+Z", false,
                                canEditScene && a_document->can_undo()))
            {
                request(EditorActionKind::Undo);
            }
            if (ImGui::MenuItem(a_context.text("Redo", "やり直す###Redo"), "Ctrl+Y", false,
                                canEditScene && a_document->can_redo()))
            {
                request(EditorActionKind::Redo);
            }
            ImGui::Separator();
            if (ImGui::MenuItem(a_context.text("Add Cube", "キューブを追加###Add Cube"), nullptr, false,
                                canEditScene && a_isInputEnabled))
            {
                request(EditorActionKind::AddCube);
            }
            if (ImGui::BeginMenu(a_context.text("Add Primitive", "プリミティブを追加###AddPrimitive"),
                                 canEditScene && a_isInputEnabled))
            {
                MenuScope primitives;
                const std::array ids{k_planeMeshId, k_sphereMeshId, k_ringMeshId, k_cylinderMeshId};
                const std::array names{"Plane", "Sphere", "Ring", "Cylinder"};
                const std::array japanese{"平面", "球", "リング", "円柱"};
                for (std::size_t index = 0; index < ids.size(); ++index)
                {
                    if (ImGui::MenuItem(a_context.text(names[index], japanese[index])))
                    {
                        request(EditorActionKind::AddBuiltinMesh);
                        a_actions.back().objectName = names[index];
                        a_actions.back().builtinMeshId = ids[index];
                    }
                }
            }
            if (ImGui::MenuItem(a_context.text("New Script...", "スクリプトを作成...###New Script..."), nullptr, false,
                                canEditScene && a_isInputEnabled && can_create_editor_script(a_context)))
            {
                request_script_creation(a_state, a_actions);
            }
            ImGui::Separator();
            if (ImGui::MenuItem(a_context.text("Audio Mixer...", "オーディオミキサー...###AudioMixerMenu"),
                                nullptr, false, canEditScene && !a_document->is_prefab() && a_isInputEnabled &&
                                    !a_context.isPlayBusy && !a_context.isBuildConfirmationRequested))
            {
                a_state.isAudioMixerVisible = true;
                ImGui::SetWindowFocus("Audio Mixer###AudioMixer");
            }
            if (ImGui::MenuItem(a_context.text("Scene Lighting...", "シーンの照明...###SceneLightingMenu"),
                                nullptr, false, canEditScene && !a_document->is_prefab() && a_isInputEnabled &&
                                    !a_context.isPlayBusy && !a_context.isBuildConfirmationRequested))
            {
                a_state.isSceneLightingVisible = true;
                ImGui::SetWindowFocus("Scene Lighting###SceneLighting");
            }
            if (ImGui::MenuItem(a_context.text("Preferences...", "環境設定...###Preferences..."), nullptr, false,
                                a_isInputEnabled && !a_context.isBuildConfirmationRequested))
            {
                a_state.isPreferencesVisible = true;
                a_state.shouldFocusPreferences = true;
            }
        }
        if (ImGui::BeginMenu(a_context.text("View", "表示###View")))
        {
            MenuScope menu;
            ImGui::MenuItem(a_context.text("UI Editor", "UI エディター###UI Editor"), nullptr,
                            &a_state.gameUiEditor.isVisible, a_document && a_context.isProjectOpen);
            ImGui::MenuItem(a_context.text("Timeline", "タイムライン###Timeline"), nullptr, &a_state.timeline.isVisible,
                            a_document && a_context.isProjectOpen && !a_document->is_prefab() && !a_context.isPlaying &&
                                !a_context.isPlayBusy);
            if (ImGui::MenuItem(a_context.text("Diagnostics", "診断###Diagnostics")))
            {
                request(EditorActionKind::ToggleDiagnostics);
            }
            if (ImGui::MenuItem(a_context.text("Reload Shaders", "シェーダー再読込###Reload Shaders"), nullptr,
                                false, a_isInputEnabled && a_context.isProjectOpen && !a_context.isPlayBusy &&
                                           !a_context.isPlaying))
            {
                request(EditorActionKind::ReloadShaders);
            }
            if (ImGui::MenuItem(a_context.text("Asset Browser", "アセットブラウザー###Asset Browser"), nullptr,
                                a_state.isAssetBrowserVisible && a_context.hasAssetBrowser, a_context.hasAssetBrowser))
            {
                a_state.isAssetBrowserVisible = !a_state.isAssetBrowserVisible;
                if (a_state.isAssetBrowserVisible)
                {
                    request(EditorActionKind::RefreshAssets);
                }
            }
            if (ImGui::MenuItem(a_context.text("Log", "ログ###Log"), nullptr, a_state.isLogVisible))
            {
                a_state.isLogVisible = !a_state.isLogVisible;
                a_state.shouldFocusLog = a_state.isLogVisible;
            }
            ImGui::MenuItem(a_context.text("Scene Shadow Atlas", "シーンのシャドウアトラス###SceneShadowAtlas"),
                            nullptr, &a_state.showSceneShadowAtlas,
                            a_context.isSceneViewEnabled && a_context.isProjectOpen);
            ImGui::Separator();
            if (ImGui::MenuItem(a_context.text("Reset Layout", "配置を初期化###Reset Layout"), nullptr, false,
                                a_isInputEnabled && (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_DockingEnable)))
            {
                a_state.shouldResetLayout = true;
                if (!a_state.isAssetBrowserVisible && a_context.hasAssetBrowser)
                {
                    request(EditorActionKind::RefreshAssets);
                }
                a_state.isAssetBrowserVisible = true;
                a_state.isLogVisible = true;
                a_state.shouldFocusLog = false;
                a_state.isBuildPanelVisible = false;
                a_state.shouldFocusBuildPanel = false;
                a_state.assetPackage.isVisible = false;
                a_state.assetPackage.shouldFocus = false;
            }
        }
        if (ImGui::BeginMenu(a_context.text("Script", "スクリプト###Script"), a_context.isProjectOpen))
        {
            MenuScope menu;
            if (ImGui::MenuItem(a_context.text("Open Visual Studio", "Visual Studio で開く###Open Visual Studio"),
                                nullptr, false, a_context.script.canOpenIde))
                request(EditorActionKind::OpenIde);
            if (ImGui::MenuItem(a_context.text("Build Scripts", "スクリプトをビルド###Build Scripts"), nullptr, false,
                                a_context.script.canBuild))
                request(EditorActionKind::BuildScripts);
            if (ImGui::MenuItem(
                    a_context.text("Cancel Script Operation", "スクリプト操作を中止###Cancel Script Operation"),
                    nullptr, false, a_context.script.canCancel))
                request(EditorActionKind::CancelScriptOperation);
            ImGui::Separator();
            if (ImGui::MenuItem(a_context.text("Reload Script Types", "スクリプト型を再読み込み###Reload Script Types"),
                                nullptr, false,
                                a_context.canPlay && !a_context.isPlayBusy && !a_context.isPlaying &&
                                    !a_context.script.isBusy))
                request(EditorActionKind::ReloadScripts);
            for (const auto &diagnostic : a_context.script.diagnostics)
            {
                const auto label = diagnostic.typeId + diagnostic.message;
                if (ImGui::MenuItem(label.c_str(), nullptr, false, a_context.script.canEditSource))
                {
                    request(EditorActionKind::OpenScriptSource);
                    a_actions.back().scriptTypeId = diagnostic.typeId;
                    a_actions.back().scriptLine = diagnostic.line;
                }
            }
            if (!a_context.script.statusText.empty())
            {
                ImGui::Separator();
                ImGui::TextUnformatted(a_context.script.statusText.data(),
                                       a_context.script.statusText.data() + a_context.script.statusText.size());
            }
        }
        if (ImGui::BeginMenu(a_context.text("Build", "ビルド###Build"),
                             a_context.isProjectOpen &&
                                 (!a_context.build.platforms.empty() || !a_context.build.statusText.empty() ||
                                  !a_context.build.logText.empty())))
        {
            MenuScope menu;
            if (ImGui::MenuItem(a_context.text("Build Settings...", "ビルド設定...###Build Settings...")))
            {
                a_state.isBuildPanelVisible = true;
                a_state.shouldFocusBuildPanel = true;
            }
            if (ImGui::MenuItem(a_context.text("Show Build Panel", "ビルドパネルを表示###Show Build Panel"), nullptr,
                                a_state.isBuildPanelVisible))
            {
                a_state.isBuildPanelVisible = !a_state.isBuildPanelVisible;
                a_state.shouldFocusBuildPanel = a_state.isBuildPanelVisible;
            }
            ImGui::Separator();
            const auto &build = a_context.build;
            const bool isBusy =
                build.isBuilding || build.isApplicationRunning || a_context.isPlaying || a_context.isPlayBusy;
            if (ImGui::MenuItem(a_context.text("Build Game", "ゲームをビルド###Build Game"), nullptr, false,
                                build.canBuild && !isBusy && has_game_build_target(build)))
                request(EditorActionKind::BuildGame);
            if (ImGui::MenuItem(a_context.text("Cancel Build", "ビルドを中止###Cancel Build"), nullptr, false,
                                build.isBuilding && build.canCancel))
                request(EditorActionKind::CancelGameBuild);
            if (ImGui::MenuItem(a_context.text("Run Game", "ゲームを起動###Run Game"), nullptr, false,
                                build.canRun && !isBusy))
                request(EditorActionKind::RunGame);
        }
    }
    if (a_state.isAudioMixerVisible && a_document && a_context.isProjectOpen && !a_document->is_prefab())
    {
        const bool canEdit = a_isInputEnabled && !a_context.isPlaying && !a_context.isPlayBusy &&
                             !a_context.isBuildConfirmationRequested && !a_document->is_transform_editing();
        draw_audio_mixer(*a_document, a_context, a_state, a_actions, canEdit);
    }
    if (a_state.isSceneLightingVisible && a_document && a_context.isProjectOpen && !a_document->is_prefab())
    {
        const bool canEdit = a_isInputEnabled && !a_context.isPlaying && !a_context.isPlayBusy &&
                             !a_context.isBuildConfirmationRequested && !a_document->is_transform_editing();
        draw_scene_lighting(*a_document, a_context, a_state, a_actions, canEdit);
    }
    // Text 入力中の Ctrl+Z 等を Scene の履歴として奪わない
    if (!a_isInputEnabled || a_context.isPlaying)
    {
        return;
    }
    const auto &io = ImGui::GetIO();
    if (!io.KeyCtrl)
    {
        return;
    }
    if (io.KeyShift && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_O, false))
    {
        if (canOpenProject)
        {
            request(EditorActionKind::OpenProject);
        }
        return;
    }
    if (!a_document || !a_context.isProjectOpen)
    {
        return;
    }
    // Effect 専用の履歴と Scene への保存操作が同じ入力で同時に走ることを防ぐ
    if (a_state.effectEditor.isOpen && a_state.effectEditor.hasEditorFocus && !io.KeyShift &&
        (ImGui::IsKeyPressed(ImGuiKey_S, false) || ImGui::IsKeyPressed(ImGuiKey_Z, false) ||
         ImGui::IsKeyPressed(ImGuiKey_Y, false)))
    {
        return;
    }
    if (!a_context.build.isBuilding && (!io.KeyShift || !a_document->is_prefab()) &&
        ImGui::IsKeyPressed(ImGuiKey_S, false))
        request(io.KeyShift ? EditorActionKind::SaveSceneAs : EditorActionKind::SaveScene);
    if (io.WantTextInput)
    {
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_N, false))
    {
        request(EditorActionKind::NewScene);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_O, false))
    {
        request(EditorActionKind::OpenScene);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Z, false) && a_document->can_undo())
    {
        request(EditorActionKind::Undo);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Y, false) && a_document->can_redo())
    {
        request(EditorActionKind::Redo);
    }
}
} // namespace cue

#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include <RenderData/EffectParticleSettings.h>

namespace cue
{
namespace
{
/// @brief 選択項目の所有値確保が失敗しても Combo の Stack を対応させる
class ComboScope final
{
  public:
    /// @brief BeginCombo が成功した Scope だけを受け持つ
    ComboScope() = default;
    /// @brief 開いた Combo を閉じる
    ~ComboScope()
    {
        ImGui::EndCombo();
    }
};

/// @brief 登録された Platform / Architecture の組合せだけを入力候補として扱う
const GameBuildPlatform *selected_platform(const EditorBuildContext &a_build)
{
    const auto found = std::find_if(a_build.platforms.begin(), a_build.platforms.end(), [&](const auto &a_platform)
                                    { return a_platform.id == a_build.selectedTarget.platform; });
    return found == a_build.platforms.end() ? nullptr : &*found;
}

/// @brief Target の候補を値で返す。Host が採用するまで表示 Context を書き換えない
void request_target(EditorUiState &a_state, std::vector<EditorAction> &a_actions, GameBuildTarget a_target)
{
    finish_transform_input(a_state, a_actions);
    EditorAction action;
    action.kind = EditorActionKind::SetGameBuildTarget;
    action.buildTarget = std::move(a_target);
    a_actions.push_back(std::move(action));
}

/// @brief 登録一覧をそのまま使い、未対応 Target を UI が暗黙に選択しない
void draw_target_selection(const EditorUiContext &a_context, EditorUiState &a_state,
                           std::vector<EditorAction> &a_actions)
{
    const auto &build = a_context.build;
    const auto *platform = selected_platform(build);
    ImGui::SetNextItemWidth(-120);
    if (ImGui::BeginCombo(a_context.text("Platform", "プラットフォーム###Platform"),
                          platform ? build.selectedTarget.platform.c_str()
                                   : a_context.text("Select platform", "プラットフォームを選択")))
    {
        ComboScope combo;
        for (const auto &entry : build.platforms)
        {
            const std::string label(entry.displayName.empty() ? entry.id : entry.displayName);
            if (ImGui::Selectable(label.c_str(), entry.id == build.selectedTarget.platform) &&
                entry.id != build.selectedTarget.platform)
            {
                auto target = build.selectedTarget;
                target.platform = entry.id;
                // 新しい Platform で Architecture が未対応なら明示的な再選択を求める
                if (std::find(entry.architectures.begin(), entry.architectures.end(), target.architecture) ==
                    entry.architectures.end())
                    target.architecture.clear();
                request_target(a_state, a_actions, std::move(target));
            }
        }
    }
    ImGui::SetNextItemWidth(-120);
    if (ImGui::BeginCombo(a_context.text("Architecture", "アーキテクチャ###Architecture"),
                          build.selectedTarget.architecture.empty()
                              ? a_context.text("Select architecture", "アーキテクチャを選択")
                              : build.selectedTarget.architecture.c_str()))
    {
        ComboScope combo;
        if (platform)
            for (const auto architecture : platform->architectures)
            {
                const std::string label(architecture);
                if (ImGui::Selectable(label.c_str(), architecture == build.selectedTarget.architecture) &&
                    architecture != build.selectedTarget.architecture)
                {
                    auto target = build.selectedTarget;
                    target.architecture = architecture;
                    request_target(a_state, a_actions, std::move(target));
                }
            }
    }
    const auto configuration = game_build_configuration_name(build.selectedTarget.configuration);
    ImGui::SetNextItemWidth(-120);
    if (ImGui::BeginCombo(a_context.text("Configuration", "構成###Configuration"),
                          configuration.empty() ? a_context.text("Select configuration", "構成を選択")
                                                : configuration.data()))
    {
        ComboScope combo;
        constexpr std::array configurations{GameBuildConfiguration::Debug, GameBuildConfiguration::Development,
                                            GameBuildConfiguration::Release};
        for (const auto value : configurations)
            if (ImGui::Selectable(game_build_configuration_name(value).data(),
                                  value == build.selectedTarget.configuration) &&
                value != build.selectedTarget.configuration)
            {
                auto target = build.selectedTarget;
                target.configuration = value;
                request_target(a_state, a_actions, std::move(target));
            }
    }
}

/// @brief Host の借用文字列を Format String として評価せず、その長さだけ表示する
void draw_value(const char *a_label, std::string_view a_value)
{
    ImGui::TextUnformatted(a_label);
    ImGui::SameLine();
    if (a_value.empty())
    {
        ImGui::TextUnformatted("--");
    }
    else
    {
        ImGui::TextUnformatted(a_value.data(), a_value.data() + a_value.size());
    }
}

/// @brief 製品用の設定を一時保持し、明示保存のときだけ Project 側へ渡す
bool draw_app_settings(const EditorUiContext &a_context, EditorUiState &a_state,
                       std::vector<EditorAction> &a_actions)
{
    const auto &build = a_context.build;
    if (!build.appSettings)
    {
        return false;
    }
    auto &input = a_state.appSettingsInput;
    const auto &saved = *build.appSettings;
    if (!input.isInitialized)
    {
        std::ranges::copy(saved.windowTitle, input.windowTitle.begin());
        std::ranges::copy(saved.executableName, input.executableName.begin());
        input.sceneResources = saved.sceneResources;
        input.cpuCacheMiB = static_cast<int>(saved.cpuCacheMiB);
        input.streamingMaxQueued = static_cast<int>(saved.streamingMaxQueued);
        input.gpuTextureBudgetMiB = static_cast<int>(saved.gpuTextureBudgetMiB);
        input.lightingMode = static_cast<int>(saved.lightingMode);
        input.display = saved.display;
        input.useScreenEdgeLod = saved.useScreenEdgeLod;
        input.useBillboardLod = saved.useBillboardLod;
        input.isVignetteEnabled = saved.isVignetteEnabled;
        input.savedVignette = saved.isVignetteEnabled;
        input.isInitialized = true;
    }
    if (input.savedVignette != saved.isVignetteEnabled)
    {
        input.savedVignette = saved.isVignetteEnabled;
        input.isVignetteEnabled = saved.isVignetteEnabled;
    }
    EditorDisabledScope disabled(!build.canEditAppSettings);
    ImGui::SetNextItemWidth(-170);
    ImGui::InputTextWithHint(a_context.text("Window title", "タイトルバー###WindowTitle"),
                             build.defaultWindowTitle.data(), input.windowTitle.data(), input.windowTitle.size());
    ImGui::SetNextItemWidth(-170);
    ImGui::InputTextWithHint(a_context.text("Executable name", "exe名###ExecutableName"),
                             build.defaultExecutableName.data(), input.executableName.data(),
                             input.executableName.size());
    ImGui::TextWrapped(a_context.text("Omit .exe. Empty fields use the project defaults.",
                                      "exe名は拡張子を除いて入力します。空欄はプロジェクトの既定値です。"));
    ImGui::SetNextItemWidth(-230);
    // Save と Build の有効判定に、入力中の予算も同じ Frame から使う
    ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true);
    ImGui::InputInt(a_context.text("GPU texture budget (MiB)", "GPUテクスチャ予算 (MiB)###GpuTextureBudget"),
                    &input.gpuTextureBudgetMiB, 0);
    ImGui::PopItemFlag();
    constexpr std::array lightingModes = {"Forward", "Clustered Forward", "Deferred"};
    ImGui::SetNextItemWidth(-230);
    ImGui::Combo(a_context.text("Lighting###AppLighting", "ライティング###AppLighting"), &input.lightingMode,
                 lightingModes.data(), static_cast<int>(lightingModes.size()));
    ImGui::Checkbox(a_context.text("Screen-edge LOD", "画面端 LOD###AppScreenEdgeLod"), &input.useScreenEdgeLod);
    ImGui::Checkbox(a_context.text("Billboard at farthest LOD", "最遠 LOD の Billboard###AppBillboardLod"),
                    &input.useBillboardLod);
    ImGui::Checkbox(a_context.text("Vignette###AppVignette", "ヴィネット###AppVignette"), &input.isVignetteEnabled);
    if (ImGui::TreeNode(a_context.text("Display###AppDisplay", "ディスプレイ###AppDisplay")))
    {
        draw_display_settings(a_context.language, input.display);
        ImGui::TreePop();
    }
    if (ImGui::TreeNode(a_context.text("Resource budgets###AppResources", "リソース予算###AppResources")))
    {
        ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true);
        ImGui::SetNextItemWidth(-230);
        ImGui::InputInt(a_context.text("CPU asset cache (MiB)", "CPUアセットキャッシュ (MiB)###CpuAssetCache"),
                        &input.cpuCacheMiB, 0);
        ImGui::SetNextItemWidth(-230);
        ImGui::InputInt(a_context.text("Pending asset requests", "アセット読込の保留件数###StreamingMaxQueued"),
                        &input.streamingMaxQueued, 0);
        ImGui::PopItemFlag();
        auto &resources = input.sceneResources;
        ImGui::Checkbox(a_context.text("Shadow atlas###AppShadows", "シャドウアトラス###AppShadows"),
                        &resources.enableShadowAtlas);
        if (!resources.enableShadowAtlas)
        {
            ImGui::TextWrapped("%s", a_context.text("Shadows and rain occlusion are unavailable without the atlas.",
                "警告　アトラス無効時は影と雨の遮蔽を描画できません。"));
        }
        ImGui::InputScalar(a_context.text("Upload MiB (0 = auto)", "転送 MiB（0は自動）###UploadMiB"),
                           ImGuiDataType_U32, &resources.uploadMiB);
        ImGui::InputScalar(a_context.text("Buffer cache MiB", "バッファ再利用 MiB###ReuseMiB"),
                           ImGuiDataType_U32, &resources.reuseMiB);
        ImGui::InputScalar(a_context.text("Particle limit###AppEffectBudget", "粒子数上限###AppEffectBudget"),
                           ImGuiDataType_U32, &resources.effectParticleBudget);
        ImGui::TextWrapped("%s", a_context.text("Applied when the packaged app starts. Insufficient upload space can prevent loading.",
            "製品App起動時に適用します。転送予算が少ないと読み込めない場合があります。"));
        ImGui::TreePop();
    }
    const bool isBudgetValid = input.sceneResources.is_valid() && input.cpuCacheMiB >= 0 &&
                               input.cpuCacheMiB <= static_cast<int>(k_maxGameAppCpuCacheMiB) &&
                               input.streamingMaxQueued >= 1 &&
                               input.streamingMaxQueued <= static_cast<int>(k_maxGameAppStreamingQueue) &&
                               input.gpuTextureBudgetMiB >= 0 &&
                               input.gpuTextureBudgetMiB <= static_cast<int>(k_maxGameAppGpuTextureMiB);
    if (!isBudgetValid)
    {
        ImGui::TextWrapped(a_context.text("CPU/GPU budgets: 0 to %u MiB. Pending requests: 1 to %u. Particles: 1 to %u.",
                                          "CPU・GPU予算は0～%u MiB、保留件数は1～%u、粒子数は1～%uで入力してください。"),
                           k_maxGameAppGpuTextureMiB, k_maxGameAppStreamingQueue, k_maxViewEffectParticles);
    }
    const bool isModified = input.sceneResources != saved.sceneResources ||
                            input.display != saved.display || saved.windowTitle != input.windowTitle.data() ||
                            saved.executableName != input.executableName.data() ||
                            static_cast<int>(saved.cpuCacheMiB) != input.cpuCacheMiB ||
                            static_cast<int>(saved.streamingMaxQueued) != input.streamingMaxQueued ||
                            static_cast<int>(saved.gpuTextureBudgetMiB) != input.gpuTextureBudgetMiB ||
                            static_cast<int>(saved.lightingMode) != input.lightingMode ||
                            saved.useScreenEdgeLod != input.useScreenEdgeLod ||
                            saved.useBillboardLod != input.useBillboardLod ||
                            saved.isVignetteEnabled != input.isVignetteEnabled;
    EditorDisabledScope unchanged(!isModified || !isBudgetValid || !input.display.is_valid());
    if (ImGui::Button(a_context.text("Save App Settings", "アプリ設定を保存###SaveAppSettings")))
    {
        finish_transform_input(a_state, a_actions);
        EditorAction action;
        action.kind = EditorActionKind::SaveGameAppSettings;
        action.appSettings = {input.windowTitle.data(), input.executableName.data(),
                              static_cast<std::uint32_t>(input.gpuTextureBudgetMiB),
                              static_cast<SceneLightingMode>(input.lightingMode), input.useScreenEdgeLod,
                              input.useBillboardLod, input.isVignetteEnabled, saved.postProcess, input.display,
                              static_cast<std::uint32_t>(input.cpuCacheMiB),
                              static_cast<std::uint32_t>(input.streamingMaxQueued), input.sceneResources};
        a_actions.push_back(std::move(action));
    }
    return isModified;
}
} // namespace

void draw_display_settings(EditorLanguage a_language, DisplaySettings &a_value)
{
    const auto text = [a_language](const char *a_en, const char *a_ja)
    { return editor_text(a_language, a_en, a_ja); };
    const char *modes[] = {text("Windowed", "ウィンドウ"), text("Borderless", "ボーダーレス"),
                           text("Exclusive fullscreen", "排他フルスクリーン")};
    int mode = static_cast<int>(a_value.mode);
    ImGui::PushItemWidth(170.0f);
    if (ImGui::Combo(text("Mode###DisplayMode", "画面モード###DisplayMode"), &mode, modes, 3))
    {
        a_value.mode = static_cast<DisplayMode>(mode);
        a_value.refreshHz = 0;
    }
    const auto number = [](const char *a_label, std::uint32_t &a_field)
    {
        ImGui::InputScalar(a_label, ImGuiDataType_U32, &a_field);
    };
    number(text("Monitor (0 = auto)###Monitor", "モニター（0 自動）###Monitor"), a_value.monitor);
    constexpr std::array sizes = {std::array{1280u, 720u}, std::array{1600u, 900u}, std::array{1920u, 1080u},
                                  std::array{1920u, 1200u}, std::array{2560u, 1440u}, std::array{3440u, 1440u},
                                  std::array{3840u, 2160u}};
    const auto resolution = std::to_string(a_value.width) + " x " + std::to_string(a_value.height);
    if (ImGui::BeginCombo(text("Resolution###Resolution", "解像度###Resolution"), resolution.c_str()))
    {
        for (const auto &[width, height] : sizes)
        {
            const auto name = std::to_string(width) + " x " + std::to_string(height);
            if (ImGui::Selectable(name.c_str(), width == a_value.width && height == a_value.height))
            {
                a_value.width = width;
                a_value.height = height;
            }
        }
        ImGui::EndCombo();
    }
    number(text("Width###OutputWidth", "幅###OutputWidth"), a_value.width);
    number(text("Height###OutputHeight", "高さ###OutputHeight"), a_value.height);
    if (a_value.mode == DisplayMode::Fullscreen)
    {
        number(text("Refresh Hz (0 = auto)###Hz", "リフレッシュレート Hz（0 自動）###Hz"), a_value.refreshHz);
    }
    constexpr std::array ratios = {std::array{0u, 0u}, std::array{4u, 3u}, std::array{16u, 9u},
                                   std::array{16u, 10u}, std::array{21u, 9u}, std::array{32u, 9u}};
    const auto aspect = [&](std::uint32_t a_w, std::uint32_t a_h) -> std::string
    {
        return !a_w && !a_h ? text("Auto", "自動") : std::to_string(a_w) + ":" + std::to_string(a_h);
    };
    if (ImGui::BeginCombo(text("Aspect ratio###Aspect", "アスペクト比###Aspect"),
                          aspect(a_value.aspectWidth, a_value.aspectHeight).c_str()))
    {
        for (const auto &[w, h] : ratios)
        {
            if (ImGui::Selectable(aspect(w, h).c_str(), w == a_value.aspectWidth && h == a_value.aspectHeight))
            {
                a_value.aspectWidth = w;
                a_value.aspectHeight = h;
            }
        }
        ImGui::EndCombo();
    }
    number(text("Custom ratio X###AspectX", "カスタム比率 横###AspectX"), a_value.aspectWidth);
    number(text("Custom ratio Y###AspectY", "カスタム比率 縦###AspectY"), a_value.aspectHeight);
    number(text("FPS cap (0 = unlimited)###MaxFps", "FPS 上限（0 無制限）###MaxFps"), a_value.maxFps);
    if (ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("%s", text("The FPS cap does not change the fixed simulation rate or frame buffering.",
                                     "描画の上限です。固定更新の周期とフレーム枠数はここでは変更できません。"));
    }
    ImGui::Checkbox(text("VSync###Sync", "垂直同期###Sync"), &a_value.isVSyncEnabled);
    const bool canTear = !a_value.isVSyncEnabled && a_value.mode != DisplayMode::Fullscreen;
    if (!canTear)
    {
        a_value.isTearingAllowed = false;
    }
    ImGui::BeginDisabled(!canTear);
    ImGui::Checkbox(text("Allow tearing###Tearing", "ティアリング許可###Tearing"), &a_value.isTearingAllowed);
    ImGui::EndDisabled();
    ImGui::PopItemWidth();
    if (!a_value.is_valid())
    {
        ImGui::TextWrapped(text("Check resolution, ratio and output limits.", "解像度、比率、出力設定の範囲を確認してください。"));
    }
}

void draw_game_display_preview(EditorLanguage a_language, GameDisplayPreview &a_preview, const DisplaySettings &a_saved)
{
    draw_display_settings(a_language, a_preview.draft);
    ImGui::TextWrapped(editor_text(a_language, "Preview only. Window mode and timing apply to the built App.",
        "解像度と比率をプレビューします。画面モードと表示タイミングは製品 App で反映します。"));
    ImGui::BeginDisabled(!a_preview.draft.is_valid());
    if (ImGui::Button(editor_text(a_language, "Apply###ApplyPreview", "適用###ApplyPreview")))
    {
        a_preview.active = a_preview.draft;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(editor_text(a_language, "Reset to build settings###ResetPreview", "ビルド設定に戻す###ResetPreview")))
    {
        a_preview.active = a_preview.draft = a_saved;
    }
}

bool has_game_build_target(const EditorBuildContext &a_build) noexcept
{
    const auto *platform = selected_platform(a_build);
    return platform &&
           std::find(platform->architectures.begin(), platform->architectures.end(),
                     a_build.selectedTarget.architecture) != platform->architectures.end() &&
           !game_build_configuration_name(a_build.selectedTarget.configuration).empty();
}

void draw_build_panel(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    const auto &build = a_context.build;
    if (!a_state.isBuildPanelVisible || (build.platforms.empty() && build.statusText.empty() && build.logText.empty()))
    {
        return;
    }
    const auto *viewport = ImGui::GetMainViewport();
    const float width = (std::max)(a_context.displayWidth, 1.0f);
    const float left = (std::min)(240.0f, width * 0.22f);
    const float right = (std::min)(300.0f, width * 0.27f);
    const float height = std::clamp(viewport->WorkSize.y - 100.0f, 280.0f, 510.0f);
    set_initial_panel(viewport->Pos.x + left, editor_panel_top() + 40, (std::max)(width - left - right, 320.0f), height);
    if (a_state.shouldFocusBuildPanel)
    {
        ImGui::SetNextWindowFocus();
        a_state.shouldFocusBuildPanel = false;
    }
    PanelScope panel(a_context.text("Build##EditorBuild", "ビルド###Build##EditorBuild"));
    if (!panel.is_visible())
    {
        return;
    }
    const bool isBusy = build.isBuilding || build.isApplicationRunning || a_context.isPlaying || a_context.isPlayBusy;
    {
        EditorDisabledScope disabled(isBusy);
        draw_target_selection(a_context, a_state, a_actions);
    }
    const bool hasUnsavedAppSettings = draw_app_settings(a_context, a_state, a_actions);
    ImGui::Separator();
    const auto request = [&](EditorActionKind a_kind)
    {
        finish_transform_input(a_state, a_actions);
        emit_editor_action(a_actions, a_kind);
    };
    {
        EditorDisabledScope disabled(!build.canBuild || isBusy || hasUnsavedAppSettings ||
                                     !has_game_build_target(build));
        if (ImGui::Button(a_context.text("Build", "ビルド###Build"), {100, 0}))
        {
            request(EditorActionKind::BuildGame);
        }
    }
    ImGui::SameLine();
    {
        EditorDisabledScope disabled(!build.canCancel || !build.isBuilding);
        if (ImGui::Button(a_context.text("Cancel Build", "中止###Cancel Build"), {110, 0}))
        {
            request(EditorActionKind::CancelGameBuild);
        }
    }
    ImGui::SameLine();
    {
        EditorDisabledScope disabled(!build.canRun || isBusy || hasUnsavedAppSettings);
        if (ImGui::Button(a_context.text("Run", "起動###Run"), {100, 0}))
        {
            request(EditorActionKind::RunGame);
        }
    }
    const auto *packageLabel =
        a_context.text("Packaged Assets...###OpenAssetPackage", "収録アセット...###OpenAssetPackage");
    const float packageWidth =
        ImGui::CalcTextSize(packageLabel, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2;
    if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + packageWidth <=
        ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x)
    {
        ImGui::SameLine();
    }
    if (ImGui::Button(packageLabel))
    {
        a_state.assetPackage.isVisible = true;
        a_state.assetPackage.shouldFocus = true;
    }
    if (build.isApplicationRunning)
        ImGui::TextUnformatted(a_context.text("Application running. Close it before building again.",
                                              "アプリの実行中です。ビルドする前にアプリを閉じてください。"));
    draw_value(a_context.text("State:", "状態"), build.statusText);
    if (build.isBuilding)
    {
        // CMake / MSBuild の完了率は取得できないため、処理中だけバーを動かす
        ImGui::ProgressBar(-static_cast<float>(ImGui::GetTime()), {-1.0f, 0.0f}, "");
    }
    if (build.exitCode)
        ImGui::Text(a_context.text("Build exit code: %u", "ビルドの終了コード %u"),
                    static_cast<unsigned>(*build.exitCode));
    draw_value(a_context.text("Startup scene:", "起動シーン"), build.startupScene);
    draw_value(a_context.text("Output:", "出力先"), build.outputDirectory);
    ImGui::TextWrapped(a_context.text("The project startup scene is packaged from saved files.",
                                      "保存済みファイルからプロジェクトの起動シーンをパッケージ化します。"));
    if (ImGui::CollapsingHeader(a_context.text("Build Log", "ビルドログ###Build Log")))
    {
        if (build.isLogTruncated)
            ImGui::TextUnformatted(a_context.text("Older output was omitted to keep the log bounded.",
                                                  "ログの容量上限に達したため、古い出力を省略しました。"));
        // 折り畳み中は巨大 Log を走査せず、展開中も Host の所有 Buffer を複写しない
        const bool isVisible =
            ImGui::BeginChild("BuildLogText", {0, 160}, ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
        struct ChildScope final
        {
            /// @brief Log 表示の例外時も Child Stack を閉じる
            ~ChildScope()
            {
                ImGui::EndChild();
            }
        } child;
        if (isVisible && !build.logText.empty())
        {
            ImGui::TextUnformatted(build.logText.data(), build.logText.data() + build.logText.size());
        }
    }
}
} // namespace cue

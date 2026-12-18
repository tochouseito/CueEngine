#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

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
        ImGui::TextUnformatted("--");
    else
        ImGui::TextUnformatted(a_value.data(), a_value.data() + a_value.size());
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
        input.gpuTextureBudgetMiB = static_cast<int>(saved.gpuTextureBudgetMiB);
        input.lightingMode = static_cast<int>(saved.lightingMode);
        input.useScreenEdgeLod = saved.useScreenEdgeLod;
        input.useBillboardLod = saved.useBillboardLod;
        input.isVignetteEnabled = saved.isVignetteEnabled;
        input.isInitialized = true;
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
    const bool isBudgetValid = input.gpuTextureBudgetMiB >= 0 &&
                               input.gpuTextureBudgetMiB <= static_cast<int>(k_maxGameAppGpuTextureMiB);
    if (!isBudgetValid)
    {
        ImGui::TextWrapped(a_context.text("Enter a budget from 0 to %u MiB.",
                                          "予算は0から%u MiBの範囲で入力してください。"),
                           k_maxGameAppGpuTextureMiB);
    }
    const bool isModified = saved.windowTitle != input.windowTitle.data() ||
                            saved.executableName != input.executableName.data() ||
                            static_cast<int>(saved.gpuTextureBudgetMiB) != input.gpuTextureBudgetMiB ||
                            static_cast<int>(saved.lightingMode) != input.lightingMode ||
                            saved.useScreenEdgeLod != input.useScreenEdgeLod ||
                            saved.useBillboardLod != input.useBillboardLod ||
                            saved.isVignetteEnabled != input.isVignetteEnabled;
    EditorDisabledScope unchanged(!isModified || !isBudgetValid);
    if (ImGui::Button(a_context.text("Save App Settings", "アプリ設定を保存###SaveAppSettings")))
    {
        finish_transform_input(a_state, a_actions);
        EditorAction action;
        action.kind = EditorActionKind::SaveGameAppSettings;
        action.appSettings = {input.windowTitle.data(), input.executableName.data(),
                              static_cast<std::uint32_t>(input.gpuTextureBudgetMiB),
                              static_cast<SceneLightingMode>(input.lightingMode), input.useScreenEdgeLod,
                              input.useBillboardLod, input.isVignetteEnabled};
        a_actions.push_back(std::move(action));
    }
    return isModified;
}
} // namespace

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
        return;
    const auto *viewport = ImGui::GetMainViewport();
    const float width = (std::max)(a_context.displayWidth, 1.0f);
    const float left = (std::min)(240.0f, width * 0.22f);
    const float right = (std::min)(300.0f, width * 0.27f);
    set_initial_panel(viewport->Pos.x + left, editor_panel_top() + 40, (std::max)(width - left - right, 320.0f), 430);
    if (a_state.shouldFocusBuildPanel)
    {
        ImGui::SetNextWindowFocus();
        a_state.shouldFocusBuildPanel = false;
    }
    PanelScope panel(a_context.text("Build##EditorBuild", "ビルド###Build##EditorBuild"));
    if (!panel.is_visible())
        return;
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
            request(EditorActionKind::BuildGame);
    }
    ImGui::SameLine();
    {
        EditorDisabledScope disabled(!build.canCancel || !build.isBuilding);
        if (ImGui::Button(a_context.text("Cancel Build", "中止###Cancel Build"), {110, 0}))
            request(EditorActionKind::CancelGameBuild);
    }
    ImGui::SameLine();
    {
        EditorDisabledScope disabled(!build.canRun || isBusy || hasUnsavedAppSettings);
        if (ImGui::Button(a_context.text("Run", "起動###Run"), {100, 0}))
            request(EditorActionKind::RunGame);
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
            ImGui::TextUnformatted(build.logText.data(), build.logText.data() + build.logText.size());
    }
}
} // namespace cue

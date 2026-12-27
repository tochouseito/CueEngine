#include "EditorUiPanels.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

#include <ProjectBuild/AssetPackage.h>

namespace cue
{
namespace
{
using AssetPackageInput = EditorUiState::AssetPackageInput;

/// @brief Cook の種類番号に対応する表示名を返す
[[nodiscard]] const char *kind_name(const EditorUiContext &a_context, std::uint32_t a_kind)
{
    const std::array names{a_context.text("Unknown", "不明"),        a_context.text("Texture", "テクスチャ"),
                           a_context.text("Material", "マテリアル"), a_context.text("Model", "モデル"),
                           a_context.text("Scene", "シーン"),        a_context.text("Shader", "シェーダー"),
                           a_context.text("Prefab", "プレハブ"),     a_context.text("Data table", "データ表"),
                           a_context.text("Audio", "音源"),          a_context.text("Effect", "エフェクト"),
                           a_context.text("Font", "フォント"),       a_context.text("Video", "動画")};
    return names[a_kind < names.size() ? a_kind : 0];
}

/// @brief 明示指定の有無とは独立に Cook の判定理由を表示する
[[nodiscard]] const char *reason_name(const EditorUiContext &a_context, std::string_view a_reason)
{
    if (a_reason == "automatic")
    {
        return a_context.text("Automatic", "自動収録");
    }
    if (a_reason == "legacy")
    {
        return a_context.text("Texture metadata", "テクスチャ設定");
    }
    if (a_reason == "explicit")
    {
        return a_context.text("Explicit", "明示指定");
    }
    if (a_reason == "dependency")
    {
        return a_context.text("Referenced", "参照あり");
    }
    if (a_reason == "unused")
    {
        return a_context.text("No inclusion rule", "収録元なし");
    }
    if (a_reason == "missing")
    {
        return a_context.text("Missing", "見つかりません");
    }
    if (a_reason == "mismatch")
    {
        return a_context.text("Type mismatch", "種類不一致");
    }
    return a_context.text("Unknown", "不明");
}

/// @brief 解決できない指定は追加不可とし、解除だけを許可する
[[nodiscard]] bool has_issue(const AssetPackageEntry &a_entry)
{
    return a_entry.reason == "missing" || a_entry.reason == "mismatch";
}

/// @brief フィルターと、パス・種類・理由・自身または参照元の ID に対する部分一致を合わせる
[[nodiscard]] bool matches_entry(const EditorUiContext &a_context, const AssetPackageEntry &a_entry,
                                 const AssetPackageInput &a_input)
{
    if ((a_input.filter == 1 && !a_entry.isIncluded) || (a_input.filter == 2 && a_entry.isIncluded) ||
        (a_input.filter == 3 && !a_entry.isExplicit) || (a_input.filter == 4 && a_entry.reason != "unused") ||
        (a_input.filter == 5 && !has_issue(a_entry)))
    {
        return false;
    }
    const std::string_view query = a_input.search.data();
    return query.empty() || matches_editor_name(a_entry.path, query) || matches_editor_name(a_entry.assetId, query) ||
           matches_editor_name(kind_name(a_context, a_entry.kind), query) ||
           matches_editor_name(reason_name(a_context, a_entry.reason), query) ||
           matches_editor_name(a_entry.reason, query) ||
           std::ranges::any_of(a_entry.referrers,
                               [&](const std::string &a_id) { return matches_editor_name(a_id, query); });
}

/// @brief 一覧または検索条件の変更時にだけ全件を確認し、並びが変わっても同じ ID を選択する
void update_results(const EditorUiContext &a_context, const AssetPackagePlan &a_plan, AssetPackageInput &a_input)
{
    const std::array filters{a_context.text("All", "すべて"),
                             a_context.text("Included", "収録予定"),
                             a_context.text("Excluded", "除外"),
                             a_context.text("Explicit", "明示指定"),
                             a_context.text("No inclusion rule", "収録元なし"),
                             a_context.text("Issues", "要修正")};
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.28f);
    const bool filterChanged =
        ImGui::Combo("##PackageFilter", &a_input.filter, filters.data(), static_cast<int>(filters.size()));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    const bool searchChanged = ImGui::InputTextWithHint(
        "##PackageSearch", a_context.text("Path, type, reason, ID or referrer ID", "パス・種類・理由・ID・参照元 ID"),
        a_input.search.data(), a_input.search.size());
    if (!filterChanged && !searchChanged && a_input.hasResults &&
        a_input.revision == a_context.build.assetPlanRevision && a_input.entryCount == a_plan.entries.size() &&
        a_input.language == a_context.language)
    {
        return;
    }

    a_input.hasResults = false;
    a_input.matches.clear();
    a_input.selectedIndex.reset();
    a_input.includedCount = 0;
    for (std::size_t i = 0; i < a_plan.entries.size(); ++i)
    {
        const auto &entry = a_plan.entries[i];
        if (entry.isIncluded)
        {
            ++a_input.includedCount;
        }
        if (!matches_entry(a_context, entry, a_input))
        {
            continue;
        }
        a_input.matches.push_back(i);
        if (entry.assetId == a_input.selectedId)
        {
            a_input.selectedIndex = i;
        }
    }
    if (!a_input.selectedIndex && !a_input.matches.empty())
    {
        a_input.selectedIndex = a_input.matches.front();
        a_input.selectedId = a_plan.entries[*a_input.selectedIndex].assetId;
    }
    a_input.entryCount = a_plan.entries.size();
    a_input.revision = a_context.build.assetPlanRevision;
    a_input.language = a_context.language;
    a_input.hasResults = true;
}

/// @brief 一覧描画中に選択 ID の確保が失敗した場合も Table を閉じる
struct TableScope final
{
    /// @brief 現在の Table を終了する
    ~TableScope()
    {
        ImGui::EndTable();
    }
};

/// @brief 収録予定と明示指定の違いが一覧でも判別できるよう、表示範囲の行だけ描画する
void draw_rows(const EditorUiContext &a_context, const AssetPackagePlan &a_plan, AssetPackageInput &a_input)
{
    constexpr auto k_flags =
        ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY;
    const float height =
        (std::max)(ImGui::GetTextLineHeightWithSpacing() * 4, ImGui::GetContentRegionAvail().y * 0.55f);
    if (!ImGui::BeginTable("##PackageRows", 6, k_flags, {0, height}))
    {
        return;
    }
    TableScope scope;
    ImGui::TableSetupColumn(a_context.text("Asset", "アセット"), ImGuiTableColumnFlags_WidthStretch, 3.0f);
    ImGui::TableSetupColumn(a_context.text("Type", "種類"), ImGuiTableColumnFlags_WidthStretch, 1.1f);
    ImGui::TableSetupColumn(a_context.text("Status", "収録予定"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn(a_context.text("Reason", "理由"), ImGuiTableColumnFlags_WidthStretch, 1.6f);
    ImGui::TableSetupColumn(a_context.text("Explicit", "明示指定"), ImGuiTableColumnFlags_WidthStretch, 0.9f);
    ImGui::TableSetupColumn(a_context.text("Referrers", "参照元"), ImGuiTableColumnFlags_WidthStretch, 0.9f);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(a_input.matches.size()));
    while (clipper.Step())
    {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
        {
            const auto index = a_input.matches[static_cast<std::size_t>(row)];
            const auto &entry = a_plan.entries[index];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const EditorIdScope id(entry.assetId.c_str());
            const auto position = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable("##PackageRow", a_input.selectedIndex == index, ImGuiSelectableFlags_SpanAllColumns))
            {
                a_input.selectedId = entry.assetId;
                a_input.selectedIndex = index;
            }
            const auto &path = entry.path.empty() ? entry.assetId : entry.path;
            ImGui::GetWindowDrawList()->AddText(position, ImGui::GetColorU32(ImGuiCol_Text), path.c_str());
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s\n%s", entry.path.c_str(), entry.assetId.c_str());
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(kind_name(a_context, entry.kind));
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(entry.isIncluded ? a_context.text("Included", "収録")
                                                    : a_context.text("Excluded", "除外"));
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(reason_name(a_context, entry.reason));
            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(entry.isExplicit ? a_context.text("Yes", "あり") : "-");
            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%zu", entry.referrers.size());
        }
    }
}

/// @brief 表示範囲の参照元について ID 順の一覧からパスを補う
void draw_referrers(const EditorUiContext &a_context, const AssetPackagePlan &a_plan, const AssetPackageEntry &a_entry)
{
    ImGui::Text(a_context.text("Direct referrers (%zu)", "直接の参照元（%zu 件）"), a_entry.referrers.size());
    if (a_entry.referrers.empty())
    {
        return;
    }
    const float height = (std::max)(ImGui::GetTextLineHeightWithSpacing() * 3, ImGui::GetContentRegionAvail().y);
    if (!ImGui::BeginTable("##PackageReferrers", 3,
                           ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable, {0, height}))
    {
        return;
    }
    TableScope scope;
    ImGui::TableSetupColumn(a_context.text("Asset", "アセット"));
    ImGui::TableSetupColumn(a_context.text("Status", "収録予定"), ImGuiTableColumnFlags_WidthFixed,
                            ImGui::GetFontSize() * 6.0f);
    ImGui::TableSetupColumn("ID");
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(a_entry.referrers.size()));
    while (clipper.Step())
    {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
        {
            const auto &id = a_entry.referrers[static_cast<std::size_t>(row)];
            const auto parent = std::ranges::lower_bound(a_plan.entries, id, {}, &AssetPackageEntry::assetId);
            const bool hasPath = parent != a_plan.entries.end() && parent->assetId == id && !parent->path.empty();
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(hasPath ? parent->path.c_str() : "-");
            if (hasPath && ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s", parent->path.c_str());
            }
            ImGui::TableSetColumnIndex(1);
            // 未収録の材質などを参照元に持つだけでは、その画像は製品へ入らない
            const bool included = hasPath && parent->isIncluded;
            ImGui::TextUnformatted(included ? a_context.text("Included", "収録") : a_context.text("Excluded", "除外"));
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(id.c_str());
        }
    }
}

/// @brief 対象が変わった場合に押下を持ち越さず、明示指定だけを所有値で Host に渡す
void draw_details(const EditorUiContext &a_context, const AssetPackagePlan &a_plan, const AssetPackageEntry &a_entry,
                  bool a_canChange, EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    ImGui::Separator();
    if (!a_entry.path.empty())
    {
        ImGui::TextWrapped("%s", a_entry.path.c_str());
    }
    const EditorIdScope id(a_entry.assetId.c_str());
    bool include = a_entry.isExplicit;
    {
        const bool editable = can_include_asset_kind(a_entry.kind) && (!has_issue(a_entry) || include);
        const EditorDisabledScope disabled(!a_canChange || !editable);
        if (ImGui::Checkbox(a_context.text("Always include###PackageExplicit", "必ず収録###PackageExplicit"), &include))
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, EditorActionKind::SetPackageInclusion);
            auto &action = a_actions.back();
            action.packageAssetId = a_entry.assetId;
            action.includeInPackage = include;
        }
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(a_entry.assetId.c_str());
    if (has_issue(a_entry))
    {
        ImGui::TextWrapped("%s",
                           a_context.text("Restore this asset or clear the invalid selection before building.",
                                          "ビルドするにはアセットを復元するか、無効な明示指定を解除してください。"));
    }
    else if (a_entry.reason == "legacy")
    {
        ImGui::TextWrapped("%s",
                           a_context.text("Texture .cuemeta enables includeInPackage even when unchecked.",
                                          "明示指定を外しても .cuemeta の includeInPackage により収録されます。"));
    }
    else if (a_entry.reason == "dependency" || a_entry.reason == "automatic")
    {
        ImGui::TextWrapped("%s", a_context.text("The current project includes this asset even when unchecked.",
                                                "現在のプロジェクトでは明示指定を外しても収録されます。"));
    }
    draw_referrers(a_context, a_plan, a_entry);
}
} // namespace

void draw_asset_package_panel(const EditorUiContext &a_context, EditorUiState &a_state,
                              std::vector<EditorAction> &a_actions)
{
    auto &input = a_state.assetPackage;
    if (!input.isVisible)
    {
        return;
    }
    const auto *viewport = ImGui::GetMainViewport();
    const float width = std::clamp(viewport->WorkSize.x - 60.0f, 360.0f, 1000.0f);
    const float height = std::clamp(viewport->WorkSize.y - 90.0f, 300.0f, 630.0f);
    set_initial_panel(viewport->Pos.x + (viewport->WorkSize.x - width) * 0.5f, editor_panel_top() + 20, width, height);
    const bool opening = input.shouldFocus;
    if (opening)
    {
        ImGui::SetNextWindowFocus();
        input.shouldFocus = false;
    }
    PanelScope panel(a_context.text("Packaged Assets###AssetPackage", "収録アセット###AssetPackage"), 0,
                     &input.isVisible);
    if (!panel.is_visible())
    {
        return;
    }
    const auto &build = a_context.build;
    const bool canRefresh = build.canRefreshAssetPlan && !build.isAssetPlanBusy && !build.isBuilding &&
                            !build.isApplicationRunning && !build.isConfiguringWorkspace && !a_context.isPlaying &&
                            !a_context.isPlayBusy && !a_context.script.isBusy;
    // 開いた時点で IDE 構成の生成中なら、排他が解けたフレームで初回解析を開始する
    const bool needsPlan = canRefresh && build.assetPlanError.empty() && (opening || !build.assetPlan);
    {
        const EditorDisabledScope disabled(!canRefresh);
        if (ImGui::Button(a_context.text("Refresh###RefreshAssetPlan", "更新###RefreshAssetPlan")) || needsPlan)
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, EditorActionKind::RefreshAssetPlan);
        }
    }
    ImGui::SameLine();
    ImGui::TextWrapped("%s",
                       a_context.text("Only saved files are analyzed. Changes to explicit selections save immediately.",
                                      "保存済みファイルのみを解析します。明示指定の変更はすぐに保存されます。"));
    if (build.isAssetPlanBusy || needsPlan)
    {
        ImGui::ProgressBar(-static_cast<float>(ImGui::GetTime()), {-1, 0}, a_context.text("Analyzing...", "解析中..."));
        return;
    }
    if (!build.assetPlanError.empty())
    {
        ImGui::TextUnformatted(a_context.text("Asset operation failed. Refresh to retry.",
                                              "アセット操作に失敗しました。更新して再試行してください。"));
        ImGui::PushTextWrapPos();
        ImGui::TextUnformatted(build.assetPlanError.data(), build.assetPlanError.data() + build.assetPlanError.size());
        ImGui::PopTextWrapPos();
        return;
    }
    if (!build.assetPlan)
    {
        input.hasResults = false;
        if (canRefresh)
        {
            ImGui::TextUnformatted(
                a_context.text("Refresh to analyze saved assets.", "更新すると収録予定を解析します。"));
        }
        else
        {
            ImGui::TextWrapped("%s",
                               a_context.text("Refresh requires a startup scene, a game target and an idle editor.",
                                              "更新には起動シーンとゲームターゲットの設定が必要です。"
                                              "実行やビルド中の場合は終了後に更新してください。"));
        }
        return;
    }

    const auto &plan = *build.assetPlan;
    update_results(a_context, plan, input);
    ImGui::Text(
        a_context.text("Included %zu   Excluded %zu   Matches %zu", "収録予定 %zu 件　除外 %zu 件　該当 %zu 件"),
        input.includedCount, input.entryCount - input.includedCount, input.matches.size());
    if (input.matches.empty())
    {
        ImGui::TextUnformatted(a_context.text("No matching assets.", "一致するアセットはありません。"));
        return;
    }
    draw_rows(a_context, plan, input);
    if (input.selectedIndex && *input.selectedIndex < plan.entries.size())
    {
        draw_details(a_context, plan, plan.entries[*input.selectedIndex], canRefresh, a_state, a_actions);
    }
}
} // namespace cue

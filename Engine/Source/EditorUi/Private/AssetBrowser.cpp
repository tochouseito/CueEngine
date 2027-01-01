#include "EditorUiPanels.h"
#include "MaterialGraph.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <utility>

#include <imgui_internal.h>

#include <Assets/AudioClip.h>

namespace cue
{
namespace
{
/// @brief Path で選択を引き直し、Snapshot の更新をまたいで Pointer を保持しない
const EditorAssetFolder *find_folder(std::span<const EditorAssetFolder> a_folders, const Path &a_path)
{
    for (const auto &folder : a_folders)
    {
        if (folder.path.utf8() == a_path.utf8())
            return &folder;
        if (const auto *selected = find_folder(folder.folders, a_path))
            return selected;
    }
    return nullptr;
}

/// @brief 表示先を変更した場合だけ選択と、元の Folder に対する検索条件を解除する
void open_folder(EditorUiState &a_state, const Path &a_folder)
{
    if (a_state.assetFolder.utf8() == a_folder.utf8())
        return;
    a_state.assetFolder = a_folder;
    a_state.selectedAsset = {};
    a_state.assetSearch.fill(0);
}

/// @brief 対象ファイルや Folder の場所を他の開発 Tool で使えるようにする
void draw_copy_path(const EditorUiContext &a_context, const Path &a_path)
{
    if (ImGui::MenuItem(a_context.text("Copy Path", "パスをコピー###Copy Path")))
        ImGui::SetClipboardText(a_path.utf8().c_str());
}

/// @brief 指定された File を Content の操作 UI へ引き渡す
void begin_workspace_operation(const EditorUiContext &a_context, EditorUiState &a_state, const Path &a_source,
                               EditorAssetOperation a_operation)
{
    a_state.workspaceSource = a_source;
    a_state.workspaceOperation = a_operation;
    a_state.workspaceDestination.fill(0);
    a_state.shouldOpenWorkspacePopup = true;
    std::string destination;
    if (a_operation == EditorAssetOperation::Rename)
    {
        destination = a_source.filename();
    }
    else if (a_operation == EditorAssetOperation::Move || a_operation == EditorAssetOperation::Copy)
    {
        destination = a_source.utf8().substr(a_context.assetContentRoot.utf8().size() + 1);
        if (a_operation == EditorAssetOperation::Copy)
        {
            destination.insert(destination.size() - a_source.extension().size(), "_copy");
        }
    }
    std::ranges::copy_n(destination.begin(), std::min(destination.size(), a_state.workspaceDestination.size() - 1),
                        a_state.workspaceDestination.begin());
}

/// @brief Content の子だけを対象にし、Source の Script 管理と競合させない
void draw_workspace_menu(const EditorUiContext &a_context, EditorUiState &a_state, const Path &a_source)
{
    if (!a_context.canManageAssets || a_context.assetContentRoot.is_empty() ||
        !a_source.utf8().starts_with(a_context.assetContentRoot.utf8() + '/'))
    {
        return;
    }
    ImGui::Separator();
    const std::array actions{
        std::pair{a_context.text("Rename...", "名前を変更..."), EditorAssetOperation::Rename},
        std::pair{a_context.text("Move...", "移動..."), EditorAssetOperation::Move},
        std::pair{a_context.text("Copy...", "複製..."), EditorAssetOperation::Copy},
        std::pair{a_context.text("Move to Trash...", "ごみ箱に移動..."), EditorAssetOperation::Trash},
    };
    for (const auto &[label, operation] : actions)
    {
        if (ImGui::MenuItem(label))
        {
            begin_workspace_operation(a_context, a_state, a_source, operation);
        }
    }
}

/// @brief 表示対象の Folder を切り替えるか返す。FileSystem は変更しない
bool draw_folder_menu(const EditorUiContext &a_context, const EditorAssetFolder &a_folder, EditorUiState &a_state)
{
    if (!ImGui::BeginPopupContextItem())
        return false;
    EditorPopupScope popup;
    const bool shouldOpen = ImGui::MenuItem(a_context.text("Open Folder", "フォルダーを開く###Open Folder"));
    ImGui::Separator();
    draw_copy_path(a_context, a_folder.path);
    draw_workspace_menu(a_context, a_state, a_folder.path);
    return shouldOpen;
}

/// @brief Folder 選択と展開を分け、右側から移動した選択先の親を展開する
void draw_folder(const EditorUiContext &a_context, const EditorAssetFolder &a_folder, EditorUiState &a_state)
{
    const auto &path = a_folder.path.utf8();
    const bool isSelected = a_state.assetFolder.utf8() == path;
    if (a_state.assetFolder.utf8().starts_with(path + '/'))
        ImGui::SetNextItemOpen(true, ImGuiCond_Always);
    ImGuiTreeNodeFlags flags =
        ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DrawLinesToNodes;
    if (isSelected)
        flags |= ImGuiTreeNodeFlags_Selected;
    if (a_folder.folders.empty())
        flags |= ImGuiTreeNodeFlags_Leaf;
    const bool isOpen = ImGui::TreeNodeEx(path.c_str(), flags, "%s %s", editor_icon::k_folder.data(),
                                         a_folder.name.c_str());
    const bool isSelectedNow = ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen();
    struct TreeScope final
    {
        bool isOpen;
        /// @brief UI の操作要求を確保できない場合も Tree を閉じる
        ~TreeScope()
        {
            if (isOpen)
                ImGui::TreePop();
        }
    } tree{isOpen};
    if (draw_folder_menu(a_context, a_folder, a_state) || isSelectedNow)
        open_folder(a_state, a_folder.path);
    if (isOpen)
        for (const auto &folder : a_folder.folders)
            draw_folder(a_context, folder, a_state);
}

/// @brief Browser からの操作を借用 Snapshot と切り離して返す
void request_asset(EditorUiState &a_state, std::vector<EditorAction> &a_actions, EditorActionKind a_kind,
                   const EditorAsset &a_asset, bool a_isEnabled = true)
{
    finish_transform_input(a_state, a_actions);
    EditorAction action;
    action.kind = a_kind;
    action.assetPath = a_asset.path;
    action.scriptTypeId = a_asset.scriptTypeId;
    action.isEnabled = a_isEnabled;
    a_actions.push_back(std::move(action));
}

/// @brief 現在の Font Size と Cell 幅に合わせ、文字列を一行で表示する
void draw_asset_name(std::string_view a_name, ImVec2 a_pos, float a_right, bool a_centered, const char *a_status)
{
    const auto textSize = ImGui::CalcTextSize(a_name.data(), a_name.data() + a_name.size());
    const bool isClipped = textSize.x > a_right - a_pos.x;
    if (a_centered && !isClipped)
        a_pos.x += (a_right - a_pos.x - textSize.x) * 0.5f;
    if (a_right > a_pos.x)
    {
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), a_pos, {a_right, a_pos.y + ImGui::GetTextLineHeight()},
                                  a_right, a_name.data(), a_name.data() + a_name.size(), &textSize);
    }
    if ((isClipped || a_status) && ImGui::BeginItemTooltip())
    {
        ImGui::TextUnformatted(a_name.data(), a_name.data() + a_name.size());
        if (a_status)
            ImGui::TextDisabled("%s", a_status);
        ImGui::EndTooltip();
    }
}

/// @brief 両モードで Path を選択 ID に使い、ダブルクリックだけを Open 操作として返す
bool draw_asset_item(EditorUiState &a_state, const Path &a_path, std::string_view a_name, std::string_view a_icon,
                     const char *a_status = nullptr)
{
    const bool isList = a_state.isAssetListVisible;
    const auto pos = ImGui::GetCursorScreenPos();
    const auto &style = ImGui::GetStyle();
    const float width = ImGui::GetContentRegionAvail().x;
    const float textHeight = ImGui::GetTextLineHeight();
    const float iconSize = ImGui::GetFontSize() * (isList ? 1.0f : 2.5f);
    const float padding = style.FramePadding.y;
    const float height = isList ? textHeight + padding * 2 : iconSize + textHeight + padding * 5;
    auto *drawList = ImGui::GetWindowDrawList();
    if (!isList && width > 0.0f)
        drawList->AddRectFilled(pos, {pos.x + width, pos.y + height}, ImGui::GetColorU32(ImGuiCol_FrameBg),
                                style.FrameRounding);

    auto flags = ImGuiSelectableFlags_AllowDoubleClick | ImGuiSelectableFlags_NoPadWithHalfSpacing;
    if (isList)
        flags |= ImGuiSelectableFlags_SpanAllColumns;
    ImGui::PushID(a_path.utf8().c_str());
    const bool wasActivated = ImGui::Selectable("##AssetEntry", a_state.selectedAsset.utf8() == a_path.utf8(),
                                              flags, {0.0f, height});
    ImGui::PopID();
    const bool shouldOpen = wasActivated && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    if (wasActivated)
        a_state.selectedAsset = a_path;

    if (ImGui::IsItemVisible())
    {
        auto *font = ImGui::GetFont();
        const auto iconExtent = font->CalcTextSizeA(iconSize, FLT_MAX, 0.0f, a_icon.data(), a_icon.data() + a_icon.size());
        const float iconX = isList ? pos.x : pos.x + (std::max)(0.0f, (width - iconExtent.x) * 0.5f);
        const float iconY = pos.y + padding * (isList ? 1.0f : 2.0f);
        const auto iconColor = ImGui::GetColorU32(a_status ? ImGuiCol_TextDisabled : ImGuiCol_Text);
        drawList->AddText(font, iconSize, {iconX, iconY}, iconColor, a_icon.data(), a_icon.data() + a_icon.size());
        const auto namePos = isList ? ImVec2{iconX + iconExtent.x + style.ItemInnerSpacing.x, iconY}
                                    : ImVec2{pos.x + style.FramePadding.x, iconY + iconSize + padding};
        draw_asset_name(a_name, namePos, pos.x + width - style.FramePadding.x, !isList, a_status);
    }
    return shouldOpen;
}

/// @brief Catalog の値を編集中の入力欄へ複写し、更新を Apply まで保留する
void begin_audio_loop_edit(const EditorUiContext &a_context, EditorUiState &a_state, const Path &a_definition)
{
    const auto clip = std::ranges::find_if(a_context.audioClips, [&](const AudioAsset &a_clip)
    {
        return a_clip.definition.utf8() == a_definition.utf8();
    });
    if (clip != a_context.audioClips.end())
    {
        a_state.editingAudioClip = clip->definition;
        a_state.audioLoopStartFrame = clip->loopStartFrame;
        a_state.audioLoopEndFrame = clip->loopEndFrame;
        a_state.audioFrameCount = 0;
        a_state.audioFrameError.clear();
        if (a_context.audioFrameCount)
        {
            const auto frames = a_context.audioFrameCount(*clip);
            if (frames.has_value())
            {
                a_state.audioFrameCount = *frames.try_value();
            }
            else
            {
                a_state.audioFrameError = frames.try_error()->operation;
            }
        }
    }
}

/// @brief 開いている Model を Asset Catalog の最新世代から探す
[[nodiscard]] const ModelAsset *model_by_path(const EditorUiContext &a_context, const Path &a_path)
{
    const auto found = std::ranges::find(a_context.models, a_path.utf8(),
        [](const ModelAsset &a_model) -> std::string_view { return a_model.source.utf8(); });
    return found == a_context.models.end() ? nullptr : &*found;
}

/// @brief 設定編集中も Window の名前と内部 ID を維持する
[[nodiscard]] const char *model_lod_title(const EditorUiContext &a_context)
{
    return a_context.text("Model LOD Settings###ModelLod", "モデルの LOD 設定###ModelLod");
}

/// @brief 確定済みの設定から独立した入力値を作り、開いている同じ Model の入力は保持する
void begin_model_lod_edit(const EditorUiContext &a_context, EditorUiState &a_state, const ModelAsset &a_model)
{
    if (a_state.editingModelLod.utf8() == a_model.source.utf8())
    {
        ImGui::SetWindowFocus(model_lod_title(a_context));
        return;
    }
    a_state.editingModelLod = a_model.source;
    a_state.modelLodLevels = a_model.lodLevels;
}

/// @brief Scene と Script の権限を両モードで共有し、対応する既存 Action を返す
void draw_asset(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions,
                const EditorAsset &a_asset)
{
    const bool isModelSource = a_asset.kind == EditorAssetKind::ModelSource ||
                               a_asset.kind == EditorAssetKind::FbxModelSource;
    const bool isObject = a_asset.kind == EditorAssetKind::Model || isModelSource ||
                          a_asset.kind == EditorAssetKind::Prefab;
    const bool isAudio = a_asset.kind == EditorAssetKind::AudioSource || a_asset.kind == EditorAssetKind::AudioClip;
    const auto icon = a_asset.kind == EditorAssetKind::Scene    ? editor_icon::k_scene
                      : a_asset.kind == EditorAssetKind::Script ? editor_icon::k_script
                      : isObject                                ? editor_icon::k_object
                      : isAudio                                 ? editor_icon::k_audio
                      : a_asset.kind == EditorAssetKind::Effect  ? editor_icon::k_effect
                                                                : editor_icon::k_file;
    const auto findMaterial = [&]
    {
        return std::ranges::find(a_context.materialAssets, a_asset.path.utf8(),
                                 [](const MaterialAsset &a_entry) -> std::string_view { return a_entry.source.utf8(); });
    };
    const auto findEffect = [&]
    {
        return std::ranges::find(a_context.effects, a_asset.path.utf8(),
            [](const EffectAsset &a_effect) -> std::string_view { return a_effect.source.utf8(); });
    };
    const char *status = a_asset.isMissing ? a_context.text("Source missing", "ソースファイル欠落") : nullptr;
    if (draw_asset_item(a_state, a_asset.path, a_asset.name, icon, status))
    {
        if ((a_asset.kind == EditorAssetKind::Scene || a_asset.kind == EditorAssetKind::Prefab) &&
            a_context.canManageAssets)
        {
            request_asset(a_state, a_actions, EditorActionKind::OpenAssetScene, a_asset);
        }
        if (a_asset.kind == EditorAssetKind::Script && a_context.script.canEditSource && !a_asset.isMissing)
            request_asset(a_state, a_actions, EditorActionKind::OpenScriptSource, a_asset);
        if (a_asset.kind == EditorAssetKind::DataTable)
        {
            a_state.previewTable = a_asset.path;
        }
        if (a_asset.kind == EditorAssetKind::AudioClip)
        {
            begin_audio_loop_edit(a_context, a_state, a_asset.path);
        }
        if (a_asset.kind == EditorAssetKind::Material)
        {
            const auto material = findMaterial();
            if (material != a_context.materialAssets.end())
            {
                begin_material_edit(a_context, a_state, *material, a_actions);
            }
        }
        if (a_asset.kind == EditorAssetKind::Model)
        {
            if (const auto *model = model_by_path(a_context, a_asset.path))
            {
                begin_model_lod_edit(a_context, a_state, *model);
            }
        }
        if (a_asset.kind == EditorAssetKind::Effect)
        {
            const auto effect = findEffect();
            if (effect != a_context.effects.end())
            {
                begin_effect_edit(a_context, a_state, *effect);
            }
        }
    }
    if (!a_asset.isMissing && a_asset.kind != EditorAssetKind::Script && ImGui::BeginDragDropSource())
    {
        const auto &path = a_asset.path.utf8();
        if ((a_asset.kind == EditorAssetKind::Effect && findEffect() != a_context.effects.end()) ||
            std::ranges::any_of(a_context.scriptReferences, [&](const EditorScriptReferenceChoice &a_choice)
            { return a_choice.path.utf8() == path; }))
        {
            ImGui::SetDragDropPayload(k_assetReferenceDragType, path.data(), path.size());
            ImGui::TextUnformatted(a_asset.name.c_str());
        }
        ImGui::EndDragDropSource();
    }
    if (ImGui::BeginPopupContextItem())
    {
        EditorPopupScope popup;
        if (a_asset.kind == EditorAssetKind::Scene)
        {
            if (ImGui::MenuItem(a_context.text("Open Scene", "シーンを開く###Open Scene"), nullptr, false,
                                a_context.canManageAssets))
                request_asset(a_state, a_actions, EditorActionKind::OpenAssetScene, a_asset);
            ImGui::Separator();
        }
        else if (a_asset.kind == EditorAssetKind::Script)
        {
            if (ImGui::MenuItem(a_context.text("Open in Visual Studio", "Visual Studio で開く###Open in Visual Studio"),
                                nullptr, false, a_context.script.canEditSource && !a_asset.isMissing))
                request_asset(a_state, a_actions, EditorActionKind::OpenScriptSource, a_asset);
            if (ImGui::MenuItem(a_context.text("Show Uses...", "使用箇所を表示...###Show Uses..."), nullptr, false,
                                a_context.canManageAssets))
                request_asset(a_state, a_actions, EditorActionKind::InspectScriptRemoval, a_asset, false);
            ImGui::Separator();
        }
        else if (a_asset.kind == EditorAssetKind::Texture || a_asset.kind == EditorAssetKind::PanoramaSource)
        {
            const auto texture = std::ranges::find(a_context.textures, a_asset.path.utf8(),
                                                   [](const TextureAsset &a_value) { return a_value.source.utf8(); });
            const auto set_color_space = [&](const char *a_label, TextureColorSpace a_space)
            {
                const bool isCurrent = texture != a_context.textures.end() && texture->colorSpace == a_space;
                if (ImGui::MenuItem(a_label, nullptr, isCurrent, a_context.canManageAssets))
                {
                    request_asset(a_state, a_actions, EditorActionKind::ImportTexture, a_asset);
                    a_actions.back().textureColorSpace = a_space;
                }
            };
            if (a_asset.kind == EditorAssetKind::Texture &&
                (texture == a_context.textures.end() || !texture->isCube))
            {
                set_color_space(a_context.text("sRGB (Color)", "sRGB（色用）###TextureSrgb"), TextureColorSpace::Srgb);
                set_color_space(a_context.text("Linear (Data)", "Linear（データ用）###TextureLinear"),
                                TextureColorSpace::Linear);
            }
            const auto extension = a_asset.path.extension();
            if ((a_asset.kind == EditorAssetKind::PanoramaSource || matches_editor_name(extension, ".png")) &&
                ImGui::MenuItem(a_context.text("Import Panorama as Cubemap",
                                              "パノラマを Cubemap に変換###ImportPanoramaCubemap"),
                                nullptr, false, a_context.canManageAssets))
            {
                request_asset(a_state, a_actions, EditorActionKind::ImportPanoramaCubemap, a_asset);
            }
            ImGui::Separator();
        }
        else if (a_asset.kind == EditorAssetKind::Material)
        {
            const auto material = findMaterial();
            if (ImGui::MenuItem(a_context.text("Open Material Inspector###EditMaterial",
                                              "マテリアルインスペクターを開く###EditMaterial"),
                                nullptr, false, material != a_context.materialAssets.end()))
            {
                begin_material_edit(a_context, a_state, *material, a_actions);
            }
            ImGui::Separator();
        }
        else if (a_asset.kind == EditorAssetKind::AudioSource)
        {
            if (ImGui::MenuItem(a_context.text("Import Audio Clip", "音声クリップをインポート"),
                                nullptr, false, a_context.canManageAssets))
            {
                request_asset(a_state, a_actions, EditorActionKind::ImportAudio, a_asset);
            }
            ImGui::Separator();
        }
        else if (a_asset.kind == EditorAssetKind::Effect)
        {
            const auto effect = findEffect();
            if (ImGui::MenuItem(a_context.text("Open Effect Editor###OpenEffectEditor",
                                              "エフェクトエディタを開く###OpenEffectEditor"),
                                nullptr, false, effect != a_context.effects.end()))
            {
                begin_effect_edit(a_context, a_state, *effect);
            }
            ImGui::Separator();
        }
        else if (a_asset.kind == EditorAssetKind::AudioClip)
        {
            if (ImGui::MenuItem(a_context.text("Edit Loop...", "ループ範囲を編集...")))
            {
                begin_audio_loop_edit(a_context, a_state, a_asset.path);
            }
            ImGui::Separator();
        }
        else if (a_asset.kind == EditorAssetKind::TableSource || a_asset.kind == EditorAssetKind::DataTable)
        {
            const auto table = std::ranges::find_if(a_context.dataTables, [&](const DataTableAsset &a_entry)
            { return a_entry.definition.utf8() == a_asset.path.utf8() || a_entry.source.utf8() == a_asset.path.utf8(); });
            const bool isRegistered = table != a_context.dataTables.end();
            const auto &source = isRegistered ? table->source : a_asset.path;
            /// 選択した名前表だけを永続 ID で Host へ渡す
            const auto requestImport = [&](std::string_view a_namesId)
            {
                EditorAction action;
                action.kind = EditorActionKind::ImportDataTable;
                action.assetPath = source;
                action.tableNamesAssetId = a_namesId;
                a_actions.push_back(std::move(action));
                if (isRegistered)
                {
                    a_state.previewTable = table->definition;
                }
            };
            if (ImGui::MenuItem(isRegistered ? a_context.text("Reimport Table", "テーブルを再取り込み")
                                           : a_context.text("Import CSV as Table", "CSVをテーブルとして取り込み"),
                                nullptr, false, a_context.canManageAssets))
            {
                requestImport({});
            }
            if ((!isRegistered || table->snapshot.kind != DataTableKind::ItemNames) &&
                ImGui::BeginMenu(a_context.text("Choose Name Table", "表示名テーブルを指定"),
                                 a_context.canManageAssets))
            {
                struct MenuScope final
                {
                    /// @brief 選択を転送するときに例外が出てもメニューを閉じる
                    ~MenuScope() { ImGui::EndMenu(); }
                } menu;
                for (const auto &names : a_context.dataTables)
                {
                    if (names.snapshot.kind == DataTableKind::ItemNames)
                    {
                        EditorIdScope id(names.assetId.c_str());
                        const auto name = names.source.stem();
                        if (ImGui::MenuItem(name.c_str()))
                        {
                            requestImport(names.assetId);
                        }
                    }
                }
            }
            if (isRegistered && ImGui::MenuItem(a_context.text("Preview Table", "テーブルをプレビュー")))
            {
                a_state.previewTable = table->definition;
            }
            ImGui::Separator();
        }
        else if (a_asset.kind == EditorAssetKind::Prefab)
        {
            if (ImGui::MenuItem(a_context.text("Edit Prefab", "Prefab を編集###EditPrefab"), nullptr, false,
                                a_context.canManageAssets))
            {
                request_asset(a_state, a_actions, EditorActionKind::OpenAssetScene, a_asset);
            }
            if (ImGui::MenuItem(
                    a_context.text("Create Prefab Variant###CreateVariant", "派生 Prefab を作成###CreateVariant"),
                    nullptr, false, a_context.canManageAssets))
            {
                request_asset(a_state, a_actions, EditorActionKind::CreatePrefabVariant, a_asset);
            }
            const auto *addLabel = a_context.isEditingPrefab
                                       ? a_context.text("Add to Prefab###AddPrefab", "Prefab に追加###AddPrefab")
                                       : a_context.text("Add to Scene", "シーンに追加###AddPrefab");
            if (ImGui::MenuItem(addLabel, nullptr, false, a_context.canManageAssets))
            {
                request_asset(a_state, a_actions, EditorActionKind::AddAssetPrefab, a_asset);
            }
            ImGui::Separator();
        }
        else if (isModelSource)
        {
            if (a_asset.kind == EditorAssetKind::ModelSource)
            {
                if (ImGui::MenuItem(a_context.text("Import / Reimport Model",
                                                   "モデルを取り込み・再取り込み###Import Model"),
                                    nullptr, false, a_context.canManageAssets))
                {
                    request_asset(a_state, a_actions, EditorActionKind::ImportModel, a_asset);
                }
                if (ImGui::MenuItem(
                        a_context.text("Reimport Model and Materials from Source###ReimportModelWithMaterial",
                                       "モデルとマテリアルを元ファイルから再取り込み###ReimportModelWithMaterial"),
                        nullptr, false, a_context.canManageAssets))
                {
                    request_asset(a_state, a_actions, EditorActionKind::ReimportModelWithMaterial, a_asset);
                }
            }
            const bool isFbx = a_asset.kind == EditorAssetKind::FbxModelSource;
            const auto *importLabel = isFbx
                ? a_context.text("Import FBX as Static Scene###ImportModelScene",
                                 "FBXを静的シーンとしてインポート###ImportModelScene")
                : a_context.text("Import as Scene###ImportModelScene", "シーンとしてインポート###ImportModelScene");
            if (ImGui::MenuItem(importLabel,
                                nullptr, false, a_context.canManageAssets && !a_context.isEditingPrefab))
            {
                request_asset(a_state, a_actions,
                              isFbx ? EditorActionKind::ImportStaticFbxScene : EditorActionKind::ImportModelScene,
                              a_asset);
            }
            if (isFbx && ImGui::MenuItem(
                    a_context.text("Import FBX with Editable Nodes###ImportFbxNodeHierarchy",
                                   "FBXをノードごとに編集できる形でインポート###ImportFbxNodeHierarchy"),
                    nullptr, false, a_context.canManageAssets && !a_context.isEditingPrefab))
            {
                request_asset(a_state, a_actions, EditorActionKind::ImportFbxNodeHierarchy, a_asset);
            }
            ImGui::Separator();
        }
        else if (a_asset.kind == EditorAssetKind::Model)
        {
            const auto *model = model_by_path(a_context, a_asset.path);
            if (ImGui::MenuItem(model_lod_title(a_context), nullptr, false, model != nullptr))
            {
                begin_model_lod_edit(a_context, a_state, *model);
            }
            if (ImGui::MenuItem(a_context.text("Add to Scene", "シーンに追加###Add to Scene"),
                                nullptr, false, a_context.canManageAssets))
                request_asset(a_state, a_actions, EditorActionKind::AddAssetModel, a_asset);
            ImGui::Separator();
        }
        draw_copy_path(a_context, a_asset.path);
        draw_workspace_menu(a_context, a_state, a_asset.path);
        if (a_asset.kind == EditorAssetKind::Script)
        {
            ImGui::Separator();
            if (ImGui::MenuItem(a_context.text("Delete from Project...", "プロジェクトから削除...###Delete from Project..."),
                                nullptr, false, a_context.canManageAssets))
                request_asset(a_state, a_actions, EditorActionKind::InspectScriptRemoval, a_asset);
        }
    }
    if (a_state.isAssetListVisible)
    {
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        const auto *type = a_context.text("File", "ファイル");
        switch (a_asset.kind)
        {
        case EditorAssetKind::Scene:
            type = a_context.text("Scene", "シーン");
            break;
        case EditorAssetKind::Script:
            type = a_context.text("C# Script", "C# スクリプト");
            break;
        case EditorAssetKind::Texture:
            type = a_context.text("Texture", "テクスチャ");
            break;
        case EditorAssetKind::PanoramaSource:
            type = a_context.text("Image", "画像");
            break;
        case EditorAssetKind::Material:
            type = a_context.text("Material", "マテリアル");
            break;
        case EditorAssetKind::ModelSource:
        case EditorAssetKind::FbxModelSource:
            type = a_context.text("Model Source", "モデルソース");
            break;
        case EditorAssetKind::Model:
            type = a_context.text("Model", "モデル");
            break;
        case EditorAssetKind::Prefab:
            type = "Prefab";
            break;
        case EditorAssetKind::AudioSource:
            type = a_context.text("Audio Source File", "音声ファイル");
            break;
        case EditorAssetKind::AudioClip:
            type = a_context.text("Audio Clip", "音声クリップ");
            break;
        case EditorAssetKind::Effect:
            type = a_context.text("Effect", "エフェクト");
            break;
        case EditorAssetKind::TableSource:
        case EditorAssetKind::DataTable:
        case EditorAssetKind::File:
            break;
        }
        ImGui::TextDisabled("%s", status ? status : type);
    }
}

/// @brief Folder 直下の検索結果を描き、表示対象が一つでもあるか返す
bool draw_assets(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions,
                 const EditorAssetFolder &a_selected)
{
    const bool isList = a_state.isAssetListVisible;
    const auto fontSize = ImGui::GetFontSize();
    const int columns = isList ? 2 : std::clamp(static_cast<int>(ImGui::GetContentRegionAvail().x / (fontSize * 7)), 1, 10);
    const auto flags = isList ? ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp
                              : ImGuiTableFlags_SizingStretchSame;
    if (!ImGui::BeginTable(isList ? "AssetList" : "AssetGrid", columns, flags))
        return true;
    struct TableScope final
    {
        /// @brief Path の所有値確保が失敗しても Table Stack を閉じる
        ~TableScope()
        {
            ImGui::EndTable();
        }
    } table;
    if (isList)
    {
        ImGui::TableSetupColumn(a_context.text("Name", "名前"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(a_context.text("Type", "種類"), ImGuiTableColumnFlags_WidthFixed, fontSize * 9);
        ImGui::TableHeadersRow();
    }
    const std::string_view query(a_state.assetSearch.data());
    const EditorAssetFolder *nextFolder = nullptr;
    bool hasEntries = false;
    for (const auto &folder : a_selected.folders)
    {
        if (!matches_editor_name(folder.name, query))
            continue;
        hasEntries = true;
        ImGui::TableNextColumn();
        const bool shouldOpenItem = draw_asset_item(a_state, folder.path, folder.name, editor_icon::k_folder);
        const bool shouldOpen = draw_folder_menu(a_context, folder, a_state);
        if (shouldOpen || shouldOpenItem)
            nextFolder = &folder;
        if (isList)
        {
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", a_context.text("Folder", "フォルダー"));
        }
    }
    for (const auto &asset : a_selected.assets)
    {
        if (!matches_editor_name(asset.name, query))
            continue;
        hasEntries = true;
        ImGui::TableNextColumn();
        draw_asset(a_context, a_state, a_actions, asset);
    }
    // 遷移で検索 Buffer を変更する前に元の Folder の描画を終える
    if (nextFolder)
        open_folder(a_state, nextFolder->path);
    return hasEntries;
}

/// @brief 自分の PC の絶対 Path を使わず、Project 内の現在地を表示する
std::string asset_location(std::span<const EditorAssetFolder> a_roots, const EditorAssetFolder &a_selected)
{
    const std::string_view selectedPath(a_selected.path.utf8());
    for (const auto &root : a_roots)
    {
        const std::string_view rootPath(root.path.utf8());
        if (selectedPath == rootPath)
            return root.name;
        if (!selectedPath.starts_with(rootPath) || selectedPath[rootPath.size()] != '/')
            continue;
        auto location = root.name;
        for (const char character : selectedPath.substr(rootPath.size()))
        {
            if (character == '/')
                location += " > ";
            else
                location += character;
        }
        return location;
    }
    return a_selected.name;
}
/// @brief 取り込みに成功した世代の読み取り専用データを表示する
void draw_table_preview(const EditorUiContext &a_context, EditorUiState &a_state)
{
    if (a_state.previewTable.is_empty())
    {
        return;
    }
    const auto table = std::ranges::find_if(a_context.dataTables, [&](const DataTableAsset &a_entry)
    { return a_entry.definition.utf8() == a_state.previewTable.utf8(); });
    if (table == a_context.dataTables.end())
    {
        a_state.previewTable = {};
        return;
    }
    bool isOpen = true;
    ImGui::SetNextWindowSize({520, 340}, ImGuiCond_FirstUseEver);
    PanelScope panel(a_context.text("Table Preview###DataTablePreview", "テーブルプレビュー###DataTablePreview"),
                     ImGuiWindowFlags_None, &isOpen);
    if (!isOpen)
    {
        a_state.previewTable = {};
    }
    if (!panel.is_visible() || !isOpen)
    {
        return;
    }
    const auto &rows = table->snapshot.rows;
    const bool isItems = table->snapshot.kind == DataTableKind::Items;
    const bool isEnemies = table->snapshot.kind == DataTableKind::Enemies;
    const bool hasEnglish = table->snapshot.hasEnglish;
    const int columnCount = isEnemies ? 5 : isItems ? 4 : hasEnglish ? 3 : 2;
    ImGui::TextUnformatted(table->source.filename().c_str());
    if (!ImGui::BeginTable("##DataTableRows", columnCount,
                           ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY))
    {
        return;
    }
    struct TableScope final
    {
        /// @brief 途中の例外でも Table の状態を復元する
        ~TableScope() { ImGui::EndTable(); }
    } scope;
    ImGui::TableSetupColumn(isItems || isEnemies ? "id" : "key");
    ImGui::TableSetupColumn(isItems || isEnemies ? "name_key" : "ja");
    if (isItems)
    {
        ImGui::TableSetupColumn("attack");
        ImGui::TableSetupColumn("price");
    }
    else if (isEnemies)
    {
        ImGui::TableSetupColumn("hp");
        ImGui::TableSetupColumn("attack");
        ImGui::TableSetupColumn("attack_interval_ms");
    }
    else if (hasEnglish)
    {
        ImGui::TableSetupColumn("en");
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step())
    {
        for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index)
        {
            const auto &row = rows[static_cast<std::size_t>(index)];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(row.id.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(row.text.c_str());
            if (isItems)
            {
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%d", row.attack);
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%d", row.price);
            }
            else if (isEnemies)
            {
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%d", row.hp);
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%d", row.attack);
                ImGui::TableSetColumnIndex(4);
                ImGui::Text("%d", row.attackIntervalMs);
            }
            else if (hasEnglish)
            {
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(row.en.c_str());
            }
        }
    }
}
/// @brief ループの端を Sample Frame 単位で編集し、定義更新を Host へ要求する
void draw_audio_loop_editor(const EditorUiContext &a_context, EditorUiState &a_state,
                            std::vector<EditorAction> &a_actions)
{
    if (a_state.editingAudioClip.is_empty())
    {
        return;
    }
    const auto clip = std::ranges::find_if(a_context.audioClips, [&](const AudioAsset &a_clip)
    {
        return a_clip.definition.utf8() == a_state.editingAudioClip.utf8();
    });
    if (clip == a_context.audioClips.end())
    {
        a_state.editingAudioClip = {};
        return;
    }
    bool isOpen = true;
    PanelScope panel(a_context.text("Audio Loop###AudioLoopEditor", "音声ループ###AudioLoopEditor"),
                     ImGuiWindowFlags_AlwaysAutoResize, &isOpen);
    if (!isOpen)
    {
        a_state.editingAudioClip = {};
    }
    if (!panel.is_visible() || !isOpen)
    {
        return;
    }
    ImGui::TextUnformatted(clip->source.filename().c_str());
    if (a_state.audioFrameCount == 0)
    {
        ImGui::TextUnformatted(a_context.text("Could not read clip length.", "音源の長さを取得できません。"));
        ImGui::TextUnformatted(a_state.audioFrameError.c_str());
        return;
    }
    ImGui::Text(a_context.text("Length: %llu PCM frames", "長さ %llu PCM フレーム"),
                static_cast<unsigned long long>(a_state.audioFrameCount));
    const EditorDisabledScope editingDisabled(!a_context.canManageAssets);
    ImGui::InputScalar(a_context.text("Start Frame###AudioStart", "開始フレーム###AudioStart"),
                       ImGuiDataType_U64, &a_state.audioLoopStartFrame);
    ImGui::InputScalar(a_context.text("End Frame (0 = clip end)###AudioEnd", "終了フレーム（0 = 末尾）###AudioEnd"),
                       ImGuiDataType_U64, &a_state.audioLoopEndFrame);
    const bool hasChanged = a_state.audioLoopStartFrame != clip->loopStartFrame ||
                            a_state.audioLoopEndFrame != clip->loopEndFrame;
    const bool hasValidRange = is_valid_audio_loop(a_state.audioLoopStartFrame, a_state.audioLoopEndFrame,
                                                  a_state.audioFrameCount);
    if (!hasValidRange)
    {
        ImGui::TextUnformatted(a_context.text("Start must precede end, and end cannot exceed the clip length.",
                                               "開始は終了より前、終了は音源の長さ以下に設定してください。"));
    }
    const EditorDisabledScope applyDisabled(!hasChanged || !hasValidRange);
    if (ImGui::Button(a_context.text("Apply", "適用")))
    {
        emit_editor_action(a_actions, EditorActionKind::SetAudioLoop);
        auto &action = a_actions.back();
        action.assetPath = clip->definition;
        action.loopStartFrame = a_state.audioLoopStartFrame;
        action.loopEndFrame = a_state.audioLoopEndFrame;
    }
}
/// @brief 距離・比率・頂点統合を一度に適用し、不正な段や途中入力を保存しない
void draw_model_lod_editor(const EditorUiContext &a_context, EditorUiState &a_state,
                           std::vector<EditorAction> &a_actions)
{
    if (a_state.editingModelLod.is_empty())
    {
        return;
    }
    const auto *model = model_by_path(a_context, a_state.editingModelLod);
    if (!model)
    {
        a_state.editingModelLod = {};
        return;
    }
    bool isOpen = true;
    PanelScope panel(model_lod_title(a_context), ImGuiWindowFlags_AlwaysAutoResize, &isOpen);
    if (!isOpen)
    {
        a_state.editingModelLod = {};
    }
    if (!panel.is_visible() || !isOpen)
    {
        return;
    }
    ImGui::TextUnformatted(model->source.filename().c_str());
    auto &levels = a_state.modelLodLevels;
    if (levels.empty())
    {
        ImGui::TextUnformatted(a_context.text("Automatic LOD", "自動 LOD"));
    }
    const EditorDisabledScope disabled(!a_context.canManageAssets);
    constexpr std::array k_weldModes{
        ModelLodVertexWeld::None, ModelLodVertexWeld::ExactAttributes, ModelLodVertexWeld::PositionOnly};
    const std::array weldLabels{
        a_context.text("Off", "統合しない"),
        a_context.text("Position, Normal, UV", "位置・法線・UV の一致"),
        a_context.text("Position Only", "位置のみの一致")};
    std::optional<std::size_t> removed;
    for (std::size_t index = 0; index < levels.size(); ++index)
    {
        ImGui::PushID(static_cast<int>(index));
        ImGui::Text("LOD %zu", index + 1);
        ImGui::SameLine();
        if (ImGui::SmallButton(a_context.text("Remove", "削除")))
        {
            removed = index;
        }
        auto &level = levels[index];
        ImGui::SetNextItemWidth(135.0f);
        ImGui::InputFloat(a_context.text("Start distance (m)###Distance", "開始距離（m）###Distance"),
                          &level.switchDistanceMeters, 0.0f, 0.0f, "%.3f");
        ImGui::SetNextItemWidth(135.0f);
        ImGui::InputFloat(a_context.text("Triangle ratio###Ratio", "三角形の割合###Ratio"),
                          &level.triangleRatio, 0.0f, 0.0f, "%.5f");
        const auto mode = std::ranges::find(k_weldModes, level.vertexWeld);
        auto selected = mode == k_weldModes.end() ? -1 : static_cast<int>(mode - k_weldModes.begin());
        ImGui::SetNextItemWidth(190.0f);
        if (ImGui::Combo(a_context.text("Vertex welding###VertexWeld", "頂点統合###VertexWeld"),
                         &selected, weldLabels.data(), static_cast<int>(weldLabels.size())))
        {
            level.vertexWeld = k_weldModes[static_cast<std::size_t>(selected)];
        }
        ImGui::PopID();
    }
    if (removed)
    {
        levels.erase(levels.begin() + static_cast<std::ptrdiff_t>(*removed));
    }
    {
        const EditorDisabledScope full(levels.size() >= k_maxModelLodLevels);
        if (ImGui::Button(a_context.text("Add LOD", "LOD を追加")))
        {
            const auto previous = levels.empty() ? ModelLodLevel{5.0f, 1.0f} : levels.back();
            levels.push_back({previous.switchDistanceMeters * 2.0f, previous.triangleRatio * 0.5f});
        }
    }
    ImGui::SameLine();
    {
        const EditorDisabledScope empty(levels.empty());
        if (ImGui::Button(a_context.text("Use automatic LOD", "自動 LOD に戻す")))
        {
            levels.clear();
        }
    }
    if (std::ranges::any_of(levels, [](const ModelLodLevel &a_level)
        { return a_level.vertexWeld == ModelLodVertexWeld::PositionOnly; }))
    {
        ImGui::TextWrapped("%s", a_context.text("Position-only welding can change shading and texture seams.",
            "位置のみの統合では、陰影やテクスチャの継ぎ目が変わることがあります。"));
    }
    const bool isValid = is_valid_model_lod_levels(levels);
    if (!isValid)
    {
        ImGui::TextWrapped("%s", a_context.text("Use increasing positive distances and decreasing ratios between 0 and 1.",
            "距離は正の昇順、割合は 0 より大きく 1 未満の降順で入力してください。"));
    }
    const EditorDisabledScope unchanged(!isValid || model->lodLevels == levels);
    if (ImGui::Button(a_context.text("Apply", "適用")))
    {
        finish_transform_input(a_state, a_actions);
        emit_editor_action(a_actions, EditorActionKind::SetModelLodLevels);
        auto &action = a_actions.back();
        action.assetPath = a_state.editingModelLod;
        action.modelLodLevels = levels;
    }
}

/// @brief 従来の Material 編集ウィンドウの配置を維持する
const char *material_inspector_title(const EditorUiContext &a_context)
{
    return a_context.text("Material Inspector###AssetMaterialColor",
                          "マテリアルインスペクター###AssetMaterialColor");
}

/// @brief Import 値に追従する選択と、再 Import でも優先する手動設定を編集する
void draw_material_alpha(const EditorUiContext &a_context, const MaterialAsset &a_material,
                         std::optional<MaterialAlpha> &a_override)
{
    auto alpha = a_override.value_or(a_material.alpha);
    constexpr std::array modes{MaterialAlphaMode::Opaque, MaterialAlphaMode::Masked, MaterialAlphaMode::Translucent};
    const std::array labels{a_context.text("Opaque", "不透明"), a_context.text("Masked", "マスク"),
                            a_context.text("Translucent", "半透明")};
    const std::array assets{a_context.text("From Asset (Opaque)###AlphaFromAsset",
                                          "アセットに従う（不透明）###AlphaFromAsset"),
                            a_context.text("From Asset (Masked)###AlphaFromAsset",
                                          "アセットに従う（マスク）###AlphaFromAsset"),
                            a_context.text("From Asset (Translucent)###AlphaFromAsset",
                                          "アセットに従う（半透明）###AlphaFromAsset")};
    const auto *assetLabel = assets[static_cast<std::size_t>(a_material.alpha.mode)];
    const auto *preview = a_override ? labels[static_cast<std::size_t>(alpha.mode)] : assetLabel;
    if (ImGui::BeginCombo(a_context.text("Blend Mode###MaterialAlphaMode", "ブレンドモード###MaterialAlphaMode"), preview))
    {
        if (ImGui::Selectable(assetLabel, !a_override))
        {
            a_override.reset();
            alpha = a_material.alpha;
        }
        for (std::size_t index = 0; index < modes.size(); ++index)
        {
            if (ImGui::Selectable(labels[index], a_override && alpha.mode == modes[index]))
            {
                alpha.mode = modes[index];
                a_override = alpha;
            }
        }
        ImGui::EndCombo();
    }
    if (alpha.mode == MaterialAlphaMode::Masked &&
        ImGui::DragFloat(a_context.text("Alpha Cutoff###MaterialAlphaCutoff", "アルファしきい値###MaterialAlphaCutoff"),
                         &alpha.cutoff, 0.01f, 0.0f, FLT_MAX, "%.3f", ImGuiSliderFlags_AlwaysClamp))
    {
        a_override = alpha;
    }
}

/// @brief Map の種類に一致する色空間の Texture2D のみ検索と Drop を受け付ける
void draw_material_map(const EditorUiContext &a_context, EditorUiState &a_state, const char *a_title,
                       const char *a_id, TextureColorSpace a_space, std::optional<std::string> &a_texture)
{
    ImGui::TextUnformatted(a_title);
    ScriptPropertyValue map;
    map.kind = ScriptPropertyKind::Asset;
    map.text = a_texture.value_or(std::string{});
    if (draw_inspector_reference(a_id, a_context.text("None", "なし"), map, ScriptAssetKind::Texture, {},
                                 a_context, a_state, a_context.canManageAssets, a_space))
    {
        if (map.text.empty())
        {
            a_texture.reset();
        }
        else
        {
            a_texture = std::move(map.text);
        }
    }
}

/// @brief 法線・発光・遮蔽と追加の反射特性を編集中の Material に保持する
void draw_surface_layers(const EditorUiContext &a_context, EditorUiState &a_state)
{
    auto &surface = a_state.materialSurface;
    auto &layers = surface.layers;
    if (ImGui::CollapsingHeader(a_context.text("Texture layers###SurfaceMaps", "表面マップ###SurfaceMaps")))
    {
        draw_material_map(a_context, a_state, a_context.text("Normal (Linear)", "法線（リニア）"),
                          "##NormalMap", TextureColorSpace::Linear, surface.normalTexture);
        ImGui::SliderFloat(a_context.text("Normal scale###NormalScale", "法線の強さ###NormalScale"),
                           &layers.normalScale, 0.0f, 8.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        draw_material_map(a_context, a_state, a_context.text("Occlusion (Linear R)", "遮蔽（リニア R）"),
                          "##OcclusionMap", TextureColorSpace::Linear, surface.occlusionTexture);
        ImGui::SliderFloat(a_context.text("AO strength###OcclusionStrength", "遮蔽の強さ###OcclusionStrength"),
                           &layers.occlusionStrength, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        draw_material_map(a_context, a_state, a_context.text("Emissive (sRGB)", "発光（sRGB）"),
                          "##EmissiveMap", TextureColorSpace::Srgb, surface.emissiveTexture);
        float emission[]{layers.emissive.x, layers.emissive.y, layers.emissive.z};
        if (ImGui::DragFloat3(a_context.text("Emission RGB###Emissive", "発光色 RGB###Emissive"),
                              emission, 0.01f, 0.0f, 65504.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp))
        {
            layers.emissive = {emission[0], emission[1], emission[2]};
        }
    }
    if (ImGui::CollapsingHeader(a_context.text("Surface layers###SurfaceLayers", "追加の反射特性###SurfaceLayers")))
    {
        ImGui::SliderFloat(a_context.text("Anisotropy###Anisotropy", "異方性###Anisotropy"),
                           &layers.anisotropy, -1.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        draw_material_map(a_context, a_state, a_context.text("Direction (Linear RG)", "異方性の方向（リニア RG）"),
                          "##AnisotropyMap", TextureColorSpace::Linear, surface.anisotropyTexture);
        ImGui::SliderFloat(a_context.text("Rotation (deg)###AnisoAngle", "異方性の回転（度）###AnisoAngle"),
                           &layers.anisotropyRotationDegrees, -360, 360, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat(a_context.text("Clear coat###ClearCoat", "クリアコート###ClearCoat"),
                           &layers.clearCoat, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat(a_context.text("Coat roughness###CoatRoughness", "膜の粗さ###CoatRoughness"),
                           &layers.coatRoughness, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        draw_material_map(a_context, a_state, a_context.text("Coat normal (Linear)", "膜の法線（リニア）"),
                          "##CoatNormalMap", TextureColorSpace::Linear, surface.coatNormalTexture);
        ImGui::SliderFloat(a_context.text("Coat normal scale###CoatScale", "膜の法線の強さ###CoatScale"),
                           &layers.coatNormalScale, 0, 8, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat(a_context.text("Sheen###Sheen", "布の光沢###Sheen"),
                           &layers.sheen, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        float tint[]{layers.sheenColor.x, layers.sheenColor.y, layers.sheenColor.z};
        if (ImGui::ColorEdit3(a_context.text("Sheen color###SheenTint", "布の反射色###SheenTint"), tint))
        {
            layers.sheenColor = {tint[0], tint[1], tint[2]};
        }
        ImGui::SliderFloat(a_context.text("Sheen roughness###SheenRoughness", "布の粗さ###SheenRoughness"),
                           &layers.sheenRoughness, 0, 1, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    }
}

/// @brief Material の入力を保持し、Base Color と質感を一度の Apply で Host へ渡す
void draw_material_editor(const EditorUiContext &a_context, EditorUiState &a_state,
                          std::vector<EditorAction> &a_actions)
{
    if (a_state.editingMaterial.is_empty())
    {
        return;
    }
    const auto material = std::ranges::find(a_context.materialAssets, a_state.editingMaterial.utf8(),
        [](const MaterialAsset &a_value) { return a_value.source.utf8(); });
    if (material == a_context.materialAssets.end())
    {
        if (a_context.isPreviewingMaterial)
        {
            emit_editor_action(a_actions, EditorActionKind::EndMaterialPreview);
        }
        a_state.editingMaterial = {};
        return;
    }
    bool isOpen = true;
    PanelScope panel(material_inspector_title(a_context), ImGuiWindowFlags_AlwaysAutoResize, &isOpen);
    if (!isOpen)
    {
        if (a_context.isPreviewingMaterial)
        {
            emit_editor_action(a_actions, EditorActionKind::EndMaterialPreview);
        }
        a_state.editingMaterial = {};
    }
    if (!panel.is_visible() || !isOpen)
    {
        return;
    }
    ImGui::TextUnformatted(material->source.filename().c_str());
    const EditorDisabledScope disabled(!a_context.canManageAssets);
    ImGui::ColorEdit4(a_context.text("Base Color###BaseColor", "ベースカラー###BaseColor"),
                      a_state.materialBaseColor.data(), ImGuiColorEditFlags_Float);
    draw_material_map(a_context, a_state, a_context.text("Base Color Map", "ベースカラーマップ"),
                      "##BaseColorMap", TextureColorSpace::Srgb, a_state.baseColorTexture);
    draw_material_alpha(a_context, *material, a_state.materialAlphaOverride);
    ImGui::Checkbox(a_context.text("Metallic/Roughness (PBR)###UseMetallicRoughness",
                                  "メタリック／ラフネス（PBR）###UseMetallicRoughness"),
                    &a_state.isEditingPbrMaterial);
    if (a_state.isEditingPbrMaterial)
    {
        ImGui::SliderFloat(a_context.text("Metallic###Metallic", "メタリック###Metallic"),
                           &a_state.materialMetallicRoughness.metallic, 0.0f, 1.0f, "%.3f",
                           ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat(a_context.text("Roughness###Roughness", "ラフネス###Roughness"),
                           &a_state.materialMetallicRoughness.roughness, 0.0f, 1.0f, "%.3f",
                           ImGuiSliderFlags_AlwaysClamp);
        draw_material_map(a_context, a_state, a_context.text("Metallic/Roughness Map", "メタリック／ラフネスマップ"),
                          "##MetallicRoughnessMap", TextureColorSpace::Linear, a_state.metallicRoughnessTexture);
    }
    draw_surface_layers(a_context, a_state);
    if (ImGui::CollapsingHeader(a_context.text("Material Graph###Graph", "マテリアルグラフ###Graph")))
    {
        draw_material_graph(a_context, a_state);
    }
    const auto metallicRoughness =
        a_state.isEditingPbrMaterial ? std::optional{a_state.materialMetallicRoughness} : std::nullopt;
    auto metallicRoughnessTexture = a_state.isEditingPbrMaterial ? a_state.metallicRoughnessTexture : std::nullopt;
    const bool validGraph = validate_material_graph(a_context, a_state);
    const auto valid = validate_material_inputs(a_context, a_state) && validGraph;
    const auto unchanged = material->baseColor == a_state.materialBaseColor &&
                           material->baseColorTexture == a_state.baseColorTexture &&
                           material->metallicRoughness == metallicRoughness &&
                           material->metallicRoughnessTexture == metallicRoughnessTexture &&
                           material->alphaOverride == a_state.materialAlphaOverride &&
                           material->surface == a_state.materialSurface;
    if (a_context.isPreviewingMaterial)
    {
        if (ImGui::Button(a_context.text("End Preview", "プレビューを終了")))
        {
            emit_editor_action(a_actions, EditorActionKind::EndMaterialPreview);
        }
        ImGui::SameLine();
    }
    const EditorDisabledScope invalid(!valid || unchanged);
    const bool preview = ImGui::Button(a_context.text("Preview in Scene", "シーンでプレビュー"));
    ImGui::SameLine();
    const bool apply = ImGui::Button(a_context.text("Apply", "適用"));
    if (preview || apply)
    {
        finish_transform_input(a_state, a_actions);
        emit_editor_action(a_actions, preview ? EditorActionKind::PreviewMaterial : EditorActionKind::SetMaterialProperties);
        auto &action = a_actions.back();
        action.assetPath = a_state.editingMaterial;
        action.materialBaseColor = a_state.materialBaseColor;
        action.baseColorTexture = a_state.baseColorTexture;
        action.materialMetallicRoughness = metallicRoughness;
        action.metallicRoughnessTexture = std::move(metallicRoughnessTexture);
        action.materialAlphaOverride = a_state.materialAlphaOverride;
        action.materialSurface = a_state.materialSurface;
    }
}
} // namespace

void begin_material_edit(const EditorUiContext &a_context, EditorUiState &a_state, const MaterialAsset &a_material,
                         std::vector<EditorAction> &a_actions)
{
    if (a_state.editingMaterial.utf8() == a_material.source.utf8())
    {
        ImGui::SetWindowFocus(material_inspector_title(a_context));
        return;
    }
    // 別のマテリアルを開く時は前の編集内容を描画から取り除く
    if (a_context.isPreviewingMaterial)
    {
        emit_editor_action(a_actions, EditorActionKind::EndMaterialPreview);
    }
    a_state.materialNodeOffsets = {};
    a_state.materialFunction = k_noMaterialInput;
    a_state.editingMaterial = a_material.source;
    a_state.materialBaseColor = a_material.baseColor;
    a_state.baseColorTexture = a_material.baseColorTexture;
    a_state.isEditingPbrMaterial = a_material.metallicRoughness.has_value();
    a_state.materialMetallicRoughness = a_material.metallicRoughness.value_or(MetallicRoughness{});
    a_state.metallicRoughnessTexture = a_material.metallicRoughnessTexture;
    a_state.materialAlphaOverride = a_material.alphaOverride;
    a_state.materialSurface = a_material.surface;
}

/// @brief File 操作を確定するまで Snapshot の借用を保持しない
void draw_workspace_popup(const EditorUiContext &a_context, EditorUiState &a_state,
                          std::vector<EditorAction> &a_actions)
{
    const auto *title = a_context.text("Asset File Operation###AssetWorkspace", "アセットのファイル操作###AssetWorkspace");
    if (a_state.shouldOpenWorkspacePopup)
    {
        a_state.shouldOpenWorkspacePopup = false;
        ImGui::OpenPopup(title);
    }
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        return;
    }
    EditorPopupScope popup;
    if (!a_state.workspaceOperation || !a_context.canManageAssets)
    {
        ImGui::CloseCurrentPopup();
        return;
    }
    const auto operation = *a_state.workspaceOperation;
    ImGui::TextUnformatted(a_state.workspaceSource.filename().c_str());
    if (operation == EditorAssetOperation::Trash)
    {
        ImGui::TextUnformatted(a_context.text("Move to project trash?", "プロジェクトのごみ箱に移動しますか？"));
    }
    else
    {
        const bool isRelative = operation == EditorAssetOperation::Move || operation == EditorAssetOperation::Copy;
        const auto *label = isRelative ? a_context.text("Path relative to Content", "コンテンツからの相対パス")
                                       : a_context.text("Name", "名前");
        ImGui::SetNextItemWidth(380.0f);
        ImGui::InputText(label, a_state.workspaceDestination.data(), a_state.workspaceDestination.size());
    }
    {
        const EditorDisabledScope disabled(operation != EditorAssetOperation::Trash && !a_state.workspaceDestination[0]);
        if (ImGui::Button(a_context.text("Apply", "適用")))
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, EditorActionKind::EditAssetFiles);
            auto &action = a_actions.back();
            action.assetPath = a_state.workspaceSource;
            action.assetOperation = operation;
            action.assetDestination = a_state.workspaceDestination.data();
            a_state.workspaceOperation.reset();
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Cancel", "キャンセル")))
    {
        a_state.workspaceOperation.reset();
        ImGui::CloseCurrentPopup();
    }
}

void draw_asset_browser(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    if (!a_context.hasAssetBrowser)
    {
        return;
    }
    draw_material_editor(a_context, a_state, a_actions);
    draw_model_lod_editor(a_context, a_state, a_actions);
    if (!a_state.isAssetBrowserVisible)
        return;

    draw_table_preview(a_context, a_state);
    draw_audio_loop_editor(a_context, a_state, a_actions);

    const auto *viewport = ImGui::GetMainViewport();
    const auto folderWidth = (std::min)(240.0f, a_context.displayWidth * 0.25f);
    const auto height = a_context.reservedBottomHeight;
    const auto top = viewport->Pos.y + a_context.displayHeight - ImGui::GetFrameHeight() - 6 - height;
    if (!find_folder(a_context.assetFolders, a_state.assetFolder))
        open_folder(a_state, a_context.assetFolders.empty() ? Path{} : a_context.assetFolders.front().path);

    set_initial_panel(viewport->Pos.x, top, folderWidth, height);
    {
        PanelScope panel(
            a_context.text("Project Folders###EditorProjectFolders", "プロジェクトフォルダー###EditorProjectFolders"));
        if (panel.is_visible())
            for (const auto &folder : a_context.assetFolders)
                draw_folder(a_context, folder, a_state);
    }

    set_initial_panel(viewport->Pos.x + folderWidth, top, a_context.displayWidth - folderWidth, height);
    PanelScope panel(a_context.text("Assets###EditorAssets", "アセット###EditorAssets"));
    if (!panel.is_visible())
        return;
    if (ImGui::RadioButton(a_context.text("Tiles###AssetGridMode", "タイル###AssetGridMode"), !a_state.isAssetListVisible))
        a_state.isAssetListVisible = false;
    ImGui::SameLine();
    if (ImGui::RadioButton(a_context.text("List###AssetListMode", "一覧###AssetListMode"), a_state.isAssetListVisible))
        a_state.isAssetListVisible = true;
    ImGui::SameLine();
    if (ImGui::Button(a_context.text("Trash", "ごみ箱")))
    {
        ImGui::OpenPopup("AssetTrash");
    }
    if (ImGui::BeginPopup("AssetTrash"))
    {
        EditorPopupScope popup;
        if (a_context.assetTrash.empty())
        {
            ImGui::TextDisabled("%s", a_context.text("Trash is empty", "ごみ箱は空です"));
        }
        for (const auto &entry : a_context.assetTrash)
        {
            const std::string label = a_context.text("Restore ", "復元 ") + entry.original + "###" + entry.id;
            if (ImGui::MenuItem(label.c_str(), nullptr, false, a_context.canManageAssets))
            {
                finish_transform_input(a_state, a_actions);
                emit_editor_action(a_actions, EditorActionKind::EditAssetFiles);
                a_actions.back().assetOperation = EditorAssetOperation::Restore;
                a_actions.back().assetDestination = entry.id;
            }
        }
    }
    if (const auto *selected = find_folder(a_context.assetFolders, a_state.assetFolder))
    {
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##AssetSearch", a_context.text("Search by name", "名前で検索"),
                                 a_state.assetSearch.data(), a_state.assetSearch.size());
        const auto location = asset_location(a_context.assetFolders, *selected);
        ImGui::TextUnformatted(location.c_str());
        ImGui::Separator();
        if (!draw_assets(a_context, a_state, a_actions, *selected))
            ImGui::TextDisabled("%s", a_state.assetSearch[0] ? a_context.text("No matching names", "一致する名前がありません")
                                                           : a_context.text("This folder is empty", "フォルダーは空です"));
    }
    if (ImGui::BeginPopupContextWindow("AssetActions",
                                       ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems))
    {
        EditorPopupScope popup;
        if (ImGui::MenuItem(a_context.text("New Script...", "スクリプトを作成...###New Script..."), nullptr, false,
                            can_create_editor_script(a_context)))
            request_script_creation(a_state, a_actions);
        const auto &root = a_context.assetContentRoot.utf8();
        const auto &folder = a_state.assetFolder.utf8();
        const bool canCreate = a_context.canManageAssets && !root.empty() &&
                               (folder == root || folder.starts_with(root + '/'));
        if (ImGui::MenuItem(a_context.text("New Folder...", "フォルダーを作成..."), nullptr, false, canCreate))
        {
            begin_workspace_operation(a_context, a_state, a_state.assetFolder, EditorAssetOperation::CreateFolder);
        }
        if (ImGui::MenuItem(a_context.text("Create Material###CreateMaterial", "マテリアルを作成###CreateMaterial"),
                            nullptr, false, canCreate))
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, EditorActionKind::CreateMaterial);
            a_actions.back().assetPath = a_state.assetFolder;
        }
        if (ImGui::MenuItem(a_context.text("Create Effect###CreateEffect", "エフェクトを作成###CreateEffect"),
                            nullptr, false, a_context.canManageAssets && !a_state.assetFolder.is_empty()))
        {
            finish_transform_input(a_state, a_actions);
            emit_editor_action(a_actions, EditorActionKind::CreateEffect);
            a_actions.back().assetPath = a_state.assetFolder;
        }
        if (ImGui::MenuItem(a_context.text("Refresh", "更新###Refresh")))
            emit_editor_action(a_actions, EditorActionKind::RefreshAssets);
    }
    draw_workspace_popup(a_context, a_state, a_actions);
}

void draw_script_removal(const EditorUiContext &a_context, EditorUiState &a_state, std::vector<EditorAction> &a_actions)
{
    const auto *title =
        a_context.scriptRemoval && !a_context.scriptRemoval->canDelete
            ? a_context.text("Script Uses###EditorDeleteScript", "使用箇所###EditorDeleteScript")
            : a_context.text("Delete Script?###EditorDeleteScript", "スクリプトを削除しますか？###EditorDeleteScript");
    if (!a_context.scriptRemoval)
    {
        if (a_state.hasScriptRemovalPopup && ImGui::BeginPopupModal(title))
        {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        a_state.hasScriptRemovalPopup = false;
        return;
    }
    if (!a_state.hasScriptRemovalPopup)
    {
        ImGui::OpenPopup(title);
        a_state.hasScriptRemovalPopup = true;
    }
    ImGui::SetNextWindowSize({640, 0}, ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
        return;
    struct ModalScope final
    {
        /// @brief 確定 Action を確保できなくても Modal Stack を戻す
        ~ModalScope()
        {
            ImGui::EndPopup();
        }
    } modal;
    const auto &removal = *a_context.scriptRemoval;
    ImGui::TextUnformatted(removal.name.data(), removal.name.data() + removal.name.size());
    ImGui::SeparatorText(a_context.text("Source files", "ソースファイル"));
    for (const auto &file : removal.files)
        ImGui::BulletText("%s", file.c_str());
    ImGui::SeparatorText(a_context.text("Scene assignments", "シーンの割り当て"));
    if (ImGui::BeginChild("ScriptUses", {0, 140}, ImGuiChildFlags_Borders))
    {
        if (removal.uses.empty())
            ImGui::TextUnformatted(a_context.text("No assignments", "割り当てなし"));
        for (const auto &use : removal.uses)
            ImGui::BulletText("%s", use.c_str());
    }
    ImGui::EndChild();
    if (removal.canDelete && removal.requiresSceneSave)
        ImGui::TextWrapped("%s", a_context.text("Save the edited scene before deleting this script.",
                                                "このスクリプトを削除する前に、編集中のシーンを保存してください。"));
    if (removal.canDelete)
    {
        if (ImGui::Button(removal.requiresSceneSave ? a_context.text("Save and review again", "保存して再確認")
                                                    : a_context.text("Delete from Project", "プロジェクトから削除")))
            emit_editor_action(a_actions, EditorActionKind::ConfirmScriptRemoval);
        ImGui::SameLine();
    }
    if (ImGui::Button(removal.canDelete ? a_context.text("Cancel", "キャンセル###Cancel")
                                        : a_context.text("Close", "閉じる###Close")) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape, ImGuiInputFlags_None, ImGuiKeyOwner_Any))
        emit_editor_action(a_actions, EditorActionKind::CancelScriptRemoval);
}
} // namespace cue

#pragma once

#include <span>
#include <string_view>

#include <EditorUi/EditorAssets.h>

namespace cue
{
class IFileSystem;
class Project;
class SceneDocument;
struct EditorDocumentLocation;

/// @brief Content ルート内の操作を実行する。失敗時は移動済みの付属 File を戻す
[[nodiscard]] Result<void> edit_asset_workspace(IFileSystem &a_files, const Project &a_project,
                                                const SceneDocument &a_document, EditorAssetOperation a_operation,
                                                const Path &a_source, std::string_view a_destination,
                                                std::span<const EditorDocumentLocation> a_trail = {});
/// @brief Project の Trash に残る候補を検証済みの ID と相対 Path に変換する
[[nodiscard]] Result<std::vector<EditorAssetTrashEntry>> scan_asset_trash(IFileSystem &a_files, const Project &a_project);
} // namespace cue

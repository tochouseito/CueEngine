#pragma once

#include <optional>
#include <string_view>
#include <utility>

#include <Scene/Scene.h>

namespace cue
{
class IFileSystem;
class Project;
class SceneDocument;

/// @brief Project 向け自動保存を確認する。File は呼出元 Thread でのみ扱う
[[nodiscard]] Result<bool> has_scene_recovery(IFileSystem &a_files, const Project &a_project,
                                              std::string_view a_gitHead);
/// @brief Content と分離した復旧 File を原子的に公開する
[[nodiscard]] Result<void> write_scene_recovery(IFileSystem &a_files, const Project &a_project,
                                                const SceneDocument &a_document, std::string_view a_gitHead);
/// @brief Scene と、保存後に外部変更のない場合に限った元の保存先を返す
[[nodiscard]] Result<std::pair<Scene, std::optional<Path>>> read_scene_recovery(
    IFileSystem &a_files, const Project &a_project, std::string_view a_gitHead);
/// @brief Scene 正本とは独立した復旧 File だけを削除する
[[nodiscard]] Result<void> remove_scene_recovery(IFileSystem &a_files, const Project &a_project);
} // namespace cue

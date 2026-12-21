#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Scene/Scene.h>

namespace cue
{
class IFileSystem;
class Project;
class SceneDocument;

/// @brief 旧形式と同じ Branch の復旧枠を列挙する。各要素は枠 ID と表示名
[[nodiscard]] Result<std::vector<std::pair<std::string, std::string>>> list_scene_recoveries(
    IFileSystem &a_files, const Project &a_project, std::string_view a_gitHead);
/// @brief Project 向け自動保存を確認する。File は呼出元 Thread でのみ扱う
[[nodiscard]] Result<bool> has_scene_recovery(IFileSystem &a_files, const Project &a_project,
                                              std::string_view a_gitHead, std::string_view a_slot = {});
/// @brief Content と分離した復旧 File を原子的に公開する
[[nodiscard]] Result<void> write_scene_recovery(IFileSystem &a_files, const Project &a_project,
                                                const SceneDocument &a_document, std::string_view a_gitHead, std::string_view a_slot = {});
/// @brief Scene と、保存後に外部変更のない場合に限った元の保存先を返す
[[nodiscard]] Result<std::pair<Scene, std::optional<Path>>> read_scene_recovery(
    IFileSystem &a_files, const Project &a_project, std::string_view a_gitHead, std::string_view a_slot = {},
    std::string *a_savedText = nullptr);
/// @brief Scene 正本とは独立した復旧 File だけを削除する
[[nodiscard]] Result<void> remove_scene_recovery(IFileSystem &a_files, const Project &a_project,
                                                 std::string_view a_slot = {});
} // namespace cue

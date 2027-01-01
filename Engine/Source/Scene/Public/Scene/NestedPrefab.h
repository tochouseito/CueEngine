#pragma once

#include <optional>
#include <stop_token>
#include <string_view>

#include <Scene/Prefab.h>

namespace cue
{
/// @brief Content 内の直下の配置を、末端の原本から順に同期した編集用定義を返す
/// 同じ原本を要求内で一度だけ解決し、保存済みの値と ID を基に差分を維持する
/// a_owner は配置先の編集中 Prefab ID。呼出中だけ FileSystem を借用し、原本を書き換えない
[[nodiscard]] Result<Prefab> resolve_nested_prefab(IFileSystem &a_files, const Path &a_root, Prefab a_source,
                                                   std::string_view a_owner = {}, std::stop_token a_stop = {});

/// @brief 保存済みの配置差分を残し、更新があれば新しい Scene を返す。変更なしは空の optional
/// 明示更新時は原本を必須とし、Play・Cook は旧 Scene 直下の原本欠落だけを許容する
[[nodiscard]] Result<std::optional<Scene>> resolve_scene_prefabs(IFileSystem &a_files, const Path &a_root,
                                                                 const Scene &a_scene, bool a_requireSources = false,
                                                                 std::stop_token a_stop = {});
} // namespace cue

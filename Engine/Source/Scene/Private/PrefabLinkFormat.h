#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include <Scene/Scene.h>

namespace cue
{
// 同じ版の原本は複数配置で共有し、保存時は Scene 内に一度だけ書く
struct PrefabBaseline final
{
    std::shared_ptr<const PrefabRevision> revision;
    bool isUsed = false;
};
using prefabBaselines = std::unordered_map<std::string, PrefabBaseline>;

/// @brief 原本の保存行を検証し、配置 ID ごとに同じ不変な本文を参照する
[[nodiscard]] Result<void> read_prefab_baseline(prefabBaselines &a_bases, std::string_view a_value);
/// @brief 配置元 ID が一致した Object にだけ基準を渡す
[[nodiscard]] Result<void> bind_prefab_baselines(prefabBaselines &a_bases, SceneDescriptor &a_scene);
/// @brief 同じ原本を使う配置 ID を初出順にまとめる
void append_prefab_baselines(std::string &a_text, const SceneDescriptor &a_scene);

/// @brief 読込中の Object に配置行を追加する。失敗時は呼出側で候補を破棄する
[[nodiscard]] Result<void> read_prefab_link(std::optional<PrefabObjectLink> &a_link, std::string_view a_key,
                                            std::string_view a_value);

/// @brief 元ファイルを開かず、配置内の対応が一意か検証する
[[nodiscard]] Result<void> validate_prefab_links(const SceneDescriptor &a_scene);

/// @brief 対応先の Object 節に配置時の対応を保存する
void append_prefab_link(std::string &a_text, const PrefabObjectLink &a_link);
} // namespace cue

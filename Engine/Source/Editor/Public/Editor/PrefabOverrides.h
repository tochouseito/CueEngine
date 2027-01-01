#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <Foundation/Result.h>

namespace cue
{
class SceneDocument;

enum class PrefabOperation
{
    Apply,
    Revert,
    Unpack,
};

/// @brief 比較時点の両側を所有する。行の番号は同じ配置・同じ Revision の間だけ有効
struct PrefabDifference final
{
    std::string objectId;
    std::string objectName;
    std::string field;
    std::string original;
    std::string current;
    bool isPlacementTransform = false;
};

/// @brief Inspector の確認に使う差分。原本の内容は配置または最後に更新した時点の版
struct PrefabOverrides final
{
    std::string placementId;
    std::uint64_t revision{};
    std::size_t linkedPlacements{};
    std::size_t linkedObjects{};
    std::vector<PrefabDifference> items;
};

/// @brief 確認済みの操作対象を所有する。item が空なら配置全体が対象
struct PrefabEdit final
{
    PrefabOperation operation = PrefabOperation::Apply;
    std::string placementId;
    std::uint64_t revision{};
    std::optional<std::size_t> item;
};

/// @brief Owner Thread で現在の配置と保存済みの版を比較する。ファイルや履歴は変更しない
[[nodiscard]] Result<PrefabOverrides> inspect_prefab_overrides(const SceneDocument &a_document,
                                                               std::string_view a_objectId);
} // namespace cue

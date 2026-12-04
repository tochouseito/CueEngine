#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include <Assets/AssetId.h>

namespace cue
{
/// @brief Prefab の本文と索引の直接依存を所有する。定義の解釈は Scene 層が行う
struct PrefabResource final
{
    std::string assetId;
    std::vector<std::byte> bytes;
    std::vector<AssetId> dependencies;
};
} // namespace cue

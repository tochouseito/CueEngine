#pragma once

#include <string>
#include <string_view>

#include <Assets/MaterialGraph.h>

namespace cue::detail
{
/// @brief Material v7 の graph 項目だけを読み、残りの項目を従来と同じ構文で扱う
[[nodiscard]] Result<MaterialGraph> parse_material_graph(std::string_view a_text);

/// @brief 検証済みのグラフから値を丸めずに一行の定義を作る
[[nodiscard]] std::string serialize_material_graph(const MaterialGraph &a_graph);
} // namespace cue::detail

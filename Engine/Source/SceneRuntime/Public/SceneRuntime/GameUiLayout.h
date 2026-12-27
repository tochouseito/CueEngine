#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include <Foundation/Result.h>
#include <RenderData/GameUi.h>
#include <Runtime/GameUiFocus.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
struct GameInputFrame;
class World;

/// @brief Owner Thread で配置を解決し、Editor と製品 App の共通形式へ変換する
[[nodiscard]] Result<std::vector<GameUiWidget>> extract_game_ui(World &a_world);
/// @brief 同じ配置で Sample を評価し、押下を受理した場合は true を返す
/// Slider の入力を押下から解放まで同じ Entity に送るため、Owner が Capture Handle を保持する
[[nodiscard]] Result<bool> update_game_ui(World &a_world, const GameInputFrame &a_input,
                                          std::optional<EntityHandle> &a_capture,
                                          std::size_t *a_requestedWidgets = nullptr, GameUiFocus *a_focus = nullptr);
} // namespace cue

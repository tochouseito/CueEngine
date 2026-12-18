#pragma once

#include <functional>
#include <memory>
#include <span>

#include <FrameGraph/FrameGraph.h>
#include <RenderData/GameUi.h>

struct ID3D12Device;

namespace cue::dx12
{
struct SceneMaterialSet;

/// @brief Game View の描画後に同じ Color へ合成する Pass。Device は Graph 停止まで借用する
[[nodiscard]] std::unique_ptr<FrameGraphPass> make_game_ui_pass(
    ID3D12Device &a_device, const char *a_color, std::function<std::span<const GameUiWidget>()> a_snapshot,
    std::function<const SceneMaterialSet *()> a_materials);
} // namespace cue::dx12

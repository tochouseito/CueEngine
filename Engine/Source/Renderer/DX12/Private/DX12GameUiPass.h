#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>

#include <Foundation/DisplaySettings.h>
#include <FrameGraph/FrameGraph.h>
#include <RenderData/GameUi.h>

struct ID3D12Device;

namespace cue::dx12
{
struct SceneMaterialSet;

/// @brief 計測時だけ CPU の画素・字形表の格納容量と全 Frame 枠の Upload 確保量を集計する
struct GameUiStorage final
{
    std::uint64_t cpuPixels = 0;
    std::uint64_t uploadAllocation = 0;
};

/// @brief 表示対象の UI と、Editor で選択した出力の縦横比。借用は描画中だけ有効
struct GameUiView final
{
    std::span<const GameUiWidget> widgets;
    double aspect = 0;
    std::span<const GameUiShape> shapes{};
    GameUiStorage *storage = nullptr;
};

/// @brief Game View の描画後に表示領域へ合成する Pass。Device は Graph 停止まで借用する
[[nodiscard]] std::unique_ptr<FrameGraphPass> make_game_ui_pass(ID3D12Device &a_device, const char *a_color,
                                                                std::function<GameUiView()> a_snapshot,
                                                                std::function<const SceneMaterialSet *()> a_materials,
                                                                DisplayRect a_output = {});
} // namespace cue::dx12

#pragma once

#include <optional>

#include <Foundation/Result.h>
#include <RenderData/RenderScene.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
class World;

/// @brief 編集用の候補または実行用に明示選択した Camera を使う
enum class SceneCameraSource
{
    Preview,
    Main,
};

/// @brief Owner Thread で同期済み World を読み取り、独立した Snapshot を生成する
/// Main Camera が未選択なら描画 Object だけを返す。選択表示用の Object ID は任意
[[nodiscard]] Result<SceneRenderSnapshot> extract_render_scene(World &a_world, bool a_includeObjectIds = false,
    SceneCameraSource a_camera = SceneCameraSource::Preview,
    std::optional<SceneInstanceHandle> a_selectionInstance = std::nullopt);
} // namespace cue

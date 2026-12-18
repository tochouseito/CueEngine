#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>

#include <Foundation/Result.h>
#include <RenderData/RenderScene.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
class World;
struct EffectEmitterDesc;

/// @brief Effect Asset の保存設定を借用する。World Owner Thread で、次の解決まで有効な範囲を返す
using effectEmitterResolver = std::function<Result<std::span<const EffectEmitterDesc>>(std::string_view)>;

/// @brief 検証済み Emitter を指定時刻の描画値に変換する。有限再生が終了済みなら値を返さない
/// 設定は呼出中だけ借用する。Texture ID の Copy は Allocation に失敗する場合がある
[[nodiscard]] std::optional<RenderEffectEmitter> sample_effect_emitter(const EffectEmitterDesc &a_emitter,
                                                                      double a_age, std::size_t a_index,
                                                                      std::uint32_t a_seed = 0);

/// @brief 編集用の候補、実行用 Main、または呼出側が指定した Camera を使う
enum class SceneCameraSource
{
    Preview,
    Main,
    Selected,
};

/// @brief Owner Thread で同期済み World を読み取り、独立した Snapshot を生成する
/// Main または Selected が未選択・無効なら描画 Object だけを返す。選択表示用の Object ID は任意
[[nodiscard]] Result<SceneRenderSnapshot> extract_render_scene(World &a_world, bool a_includeObjectIds = false,
    SceneCameraSource a_camera = SceneCameraSource::Preview,
    std::optional<SceneInstanceHandle> a_selectionInstance = std::nullopt,
    std::optional<EntityHandle> a_selectedCamera = std::nullopt,
    const effectEmitterResolver &a_resolveEffect = {});
} // namespace cue

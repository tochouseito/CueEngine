#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>

#include <Assets/EffectModule.h>
#include <Foundation/Result.h>
#include <Math/Transform.h>
#include <RenderData/RenderScene.h>
#include <Runtime/WorldHandle.h>

namespace cue
{
class World;
struct EffectEmitterDesc;

/// @brief Effect Asset の保存設定を借用する。World Owner Thread で、次の解決まで有効な範囲を返す
using effectEmitterResolver = std::function<Result<std::span<const EffectEmitterDesc>>(std::string_view)>;

/// @brief 一つの再生に対する借用値。非表示と Solo は Preview だけに指定する
struct EffectSampleInput final
{
    math::floatTransform pose{};
    double age = 0;
    std::uint32_t seed = 0;
    EffectParameters parameters;
    std::span<const std::uint32_t> hiddenNodes;
    std::uint32_t soloNode = 0;
    std::uint64_t playbackKey = 0;
};

/// @brief 同じ Asset を複数の Entity や参照ノードから再生しても履歴を共有しない
[[nodiscard]] constexpr std::uint64_t effect_instance_key(std::uint64_t a_parent, std::uint64_t a_child) noexcept
{
    const auto key = a_parent ^ (a_child + 0x9e3779b97f4a7c15ull + (a_parent << 6) + (a_parent >> 2));
    return key ? key : 1;
}

/// @brief Owner Thread で階層とスタックを評価し Snapshot に追加する。失敗時は追加前の状態へ戻す
/// 参照先は呼出中に解決する。定義の所有者は再帰中も親の定義を保持する
[[nodiscard]] Result<void> append_effect_snapshot(SceneRenderSnapshot &a_snapshot, std::uint32_t &a_remaining,
    std::span<const EffectEmitterDesc> a_nodes, const EffectSampleInput &a_input, const effectEmitterResolver &a_resolve);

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

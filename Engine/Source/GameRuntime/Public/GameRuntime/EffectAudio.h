#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string_view>

#include <Assets/EffectAsset.h>
#include <Foundation/Result.h>
#include <SceneRuntime/RenderSceneExtraction.h>

namespace cue
{
/// @brief 再生中に通過した範囲。先頭再生時は before を負にし、Seek 時には発音要求を作らない
struct EffectAudioStep final
{
    double before = -1.0;
    double after = 0.0;
    // Preview の区間再生が折り返した Frame にだけ有効な半開区間
    double loopStart = 0.0;
    double loopEnd = 0.0;
    std::span<const std::uint32_t> hiddenNodes;
    std::uint32_t soloNode = 0;
};

/// @brief 発音点を通過したノードの音源 ID と音量を通知する。ID は呼出中だけ借用する
using effectSoundCallback = std::function<void(std::string_view, float)>;

/// @brief 親の遅延と子 Effect の再生周期を含めて発音する。長い更新では各ノード一回まで
/// 入力と参照解決先は呼出完了まで有効とし、通知中には変更しない
[[nodiscard]] Result<void> emit_effect_audio(std::span<const EffectEmitterDesc> a_nodes,
                                             const EffectAudioStep &a_step, const effectEmitterResolver &a_resolve,
                                             const effectSoundCallback &a_play);
} // namespace cue

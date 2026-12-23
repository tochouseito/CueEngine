#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "EditorUiPanels.h"

namespace cue
{
/// @brief 直接の放出だけを加算する。参照先の数は展開後に実際の描画枠で検査する
[[nodiscard]] inline std::uint32_t effect_particle_count(std::span<const EffectEmitterDesc> a_nodes) noexcept
{
    std::uint32_t count = 0;
    for (const auto &node : a_nodes)
    {
        if (node.node.kind == EffectNodeKind::Emitter)
        {
            count += node.count;
        }
    }
    return count;
}

/// @brief 階層の並びと Preview 限定の表示状態を編集する
void draw_effect_hierarchy(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input);

/// @brief 表示用の状態と分けて、発生元・軌跡・距離制御を含む保存対象を直接編集する
void draw_effect_advanced(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input);

/// @brief 時刻を進め、Timeline が非表示でも再生状態を維持する
void advance_effect_preview(EditorUiState::EffectEditorInput &a_input);

/// @brief 実時間と親からの相対時刻を変換して時刻や長さを編集する
void draw_effect_timeline(const EditorUiContext &a_context, EditorUiState::EffectEditorInput &a_input);

/// @brief 演算と接続はスタックの実データを使い、キャンバス位置だけをエディタで管理する
void draw_effect_graph(const EditorUiContext &a_context, EffectModule &a_module,
                       std::span<const char *const> a_labels);
} // namespace cue

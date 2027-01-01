#pragma once

#include <string>
#include <vector>

#include <Foundation/TextParser.h>
#include <Scene/Timeline.h>

namespace cue
{
struct SceneDescriptor;

/// @brief ヘッダー内の行を直前の Timeline / Track に追加する。失敗した読込候補は呼出側で破棄する
[[nodiscard]] Result<void> read_timeline_row(std::vector<SceneTimeline> &a_timelines, const text::Line &a_row,
                                             const text::KeyValue &a_field);

/// @brief 全 Object とマーカーが揃った段階で同じ Scene 内の参照を照合する
[[nodiscard]] Result<void> validate_timelines(const SceneDescriptor &a_descriptor);

/// @brief 検証済みの定義を順序を変えずに追記する
void append_timeline(std::string &a_text, const SceneTimeline &a_timeline);
} // namespace cue

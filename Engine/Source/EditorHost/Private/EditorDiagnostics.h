#pragma once

#include <EditorHost/EditorHost.h>
#include <EditorUi/EditorLanguage.h>

namespace cue
{
/// @brief Main が取得した計測 Snapshot を既定 Test Window に表示する
[[nodiscard]] Result<void> draw_editor_diagnostics(const FrameTimingInfo &a_frameTiming,
                                                   const ImGuiTimingInfo &a_uiTiming,
                                                   const MainFrameGraphPerformance &a_graphPerformance,
                                                   const InputLatencyInfo &a_inputLatency, const Project *a_project,
                                                   const Scene *a_scene, EditorLanguage a_language);
} // namespace cue

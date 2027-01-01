# ImGui の Panel は Native Host と編集ドメインから分離し、操作要求だけを返す
find_package(imgui CONFIG REQUIRED GLOBAL)
find_package(imguizmo CONFIG REQUIRED GLOBAL)
add_library(Cue.Editor.Ui STATIC
    Private/EditorUi.cpp
    Private/AnimationStateEditor.cpp
    Private/AnimationControllerEditor.cpp
    Private/GameUiEditor.cpp
    Private/SceneTimelineEditor.cpp
    Private/SceneTimelineCanvas.cpp
    Private/SceneMenuBar.cpp
    Private/ObjectListPanel.cpp
    Private/TransformInspectorPanel.cpp
    Private/NavigationInspector.cpp
    Private/SplineEditor.cpp
    Private/ScriptInspectorPanel.cpp
    Private/SceneViewPanel.cpp
    Private/BuildPanel.cpp
    Private/AssetPackagePanel.cpp
    Private/AssetBrowser.cpp
    Private/MaterialGraph.cpp
    Private/EffectEditor.cpp
    Private/EffectHierarchy.cpp
    Private/EffectModules.cpp
    Private/EffectAdvanced.cpp
    Private/EffectGraph.cpp
    Private/EffectTimeline.cpp
)
target_include_directories(Cue.Editor.Ui PUBLIC Public)
target_link_libraries(Cue.Editor.Ui
    PUBLIC Cue.Assets Cue.Foundation Cue.Math Cue.RenderData Cue.ScriptData Cue.Editor Cue.ProjectBuild
    PRIVATE Cue.Navigation Cue.Scene Cue.SceneRuntime imgui::imgui imguizmo::imguizmo
)
target_compile_features(Cue.Editor.Ui PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(Cue.Editor.Ui PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
endif()

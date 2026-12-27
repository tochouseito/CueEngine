# Game Code は Editor と異なる Process でだけ実行する
add_executable(CuePlayHost WIN32 Main.cpp)
target_link_libraries(CuePlayHost
    PRIVATE Cue.Assets Cue.Platform Cue.Runtime.Frame Cue.Scene Cue.ScriptPlay Cue.ScriptRuntime.Windows
        Cue.GameRuntime Cue.Jobs Cue.WindowsHost Cue.Renderer.SceneRender Cue.Renderer.DX12 Cue.Platform.Windows
        Cue.Foundation.Windows Cue.EngineInstallation shell32
)
target_compile_features(CuePlayHost PRIVATE cxx_std_20)
target_compile_definitions(CuePlayHost PRIVATE CUE_REPOSITORY_ROOT="${PROJECT_SOURCE_DIR}")
set_target_properties(CuePlayHost PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
if(MSVC)
    target_compile_options(CuePlayHost PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
    target_link_options(CuePlayHost PRIVATE $<$<CONFIG:Development>:/DEBUG>)
endif()
cue_copy_shader_runtime(CuePlayHost)
# Editor と同じ出力先の PlayHost に組版ライブラリを揃える
add_custom_command(TARGET CuePlayHost POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:Cue.Text.freetype>"
        "$<TARGET_FILE:Cue.Text.harfbuzz>" "$<TARGET_FILE_DIR:CuePlayHost>" VERBATIM)
# 同じ出力先にある Cook 用 Tool と音声 DLL の配置を共有する
add_dependencies(CuePlayHost CueHostAudioRuntime)

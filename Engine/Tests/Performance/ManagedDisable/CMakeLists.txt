cue_add_game_scripts(DisableGame)
# 親はゲームを直接実行せず Editor と同じ PlayClient で Scene を子に送る
if(TARGET Cue.ScriptPlay)
    add_executable(DisablePlay Play.cpp)
    target_link_libraries(DisablePlay PRIVATE Cue.ScriptPlay Cue.Scene)
    target_compile_options(DisablePlay PRIVATE /utf-8 /O2)
    set_target_properties(DisablePlay PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
endif()

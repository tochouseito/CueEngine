# Table Cook は製品 Build のホスト処理として実行し、Game Runtime にリンクしない
add_executable(CueDataTableCooker DataTableCooker.cpp)
target_link_libraries(CueDataTableCooker PRIVATE Cue.Assets Cue.Platform.Windows Cue.Foundation.Windows)
target_compile_features(CueDataTableCooker PRIVATE cxx_std_20)
set_target_properties(CueDataTableCooker PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
if(MSVC)
    target_compile_options(CueDataTableCooker PRIVATE /utf-8)
endif()

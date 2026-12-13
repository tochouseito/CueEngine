# Asset Cook は製品 Build のホスト処理として実行し、Game Runtime にリンクしない
add_executable(CueAssetCooker AssetCooker.cpp)
target_link_libraries(CueAssetCooker PRIVATE Cue.Assets Cue.Platform.Windows Cue.Foundation.Windows)
target_compile_features(CueAssetCooker PRIVATE cxx_std_20)
set_target_properties(CueAssetCooker PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
if(MSVC)
    target_compile_options(CueAssetCooker PRIVATE /utf-8
        $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
    target_link_options(CueAssetCooker PRIVATE $<$<CONFIG:Development>:/DEBUG>)
endif()

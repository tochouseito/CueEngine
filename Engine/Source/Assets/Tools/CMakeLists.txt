# Asset Cook は製品 Build のホスト処理として実行し、Game Runtime にリンクしない
add_executable(CueAssetCooker AssetCooker.cpp AssetIndex.cpp)
target_link_libraries(CueAssetCooker
    PRIVATE Cue.Foundation Cue.Platform Cue.Assets Cue.Platform.Windows Cue.Foundation.Windows Cue.Project Cue.RenderData
            Cue.Scene
)
target_compile_features(CueAssetCooker PRIVATE cxx_std_20)
set_target_properties(CueAssetCooker PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")

# 依存索引は制作側に閉じる。ゲームには完成した Pack だけを渡す
set(taskSqlRoot "${cueInstalledPackages}/x64-windows")
target_include_directories(CueAssetCooker PRIVATE "${taskSqlRoot}/include")
target_link_libraries(CueAssetCooker PRIVATE "${taskSqlRoot}/$<$<CONFIG:Debug>:debug/>lib/sqlite3.lib")

# SDK から製品だけをビルドする場合も、この Directory は PlayHost とは独立して読み込まれる
# 音源の検査と再生で使う DLL を共通の出力先へ一度だけ配置する
add_custom_target(CueHostAudioRuntime
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:CueAssetCooker>"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${taskSqlRoot}/$<$<CONFIG:Debug>:debug/>bin/sqlite3.dll"
        "$<TARGET_FILE:Vorbis::vorbisfile>" "$<TARGET_FILE:Vorbis::vorbis>" "$<TARGET_FILE:Ogg::ogg>"
        "$<TARGET_FILE_DIR:CueAssetCooker>"
    VERBATIM)
add_dependencies(CueAssetCooker CueHostAudioRuntime)
if(MSVC)
    target_compile_options(CueAssetCooker PRIVATE /utf-8
        $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
    target_link_options(CueAssetCooker PRIVATE $<$<CONFIG:Development>:/DEBUG>)
endif()

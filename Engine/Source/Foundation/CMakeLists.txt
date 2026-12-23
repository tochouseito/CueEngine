# Error と Result は Header のみで公開する
add_library(Cue.Foundation INTERFACE)

target_include_directories(Cue.Foundation INTERFACE
    Public
)

target_compile_features(Cue.Foundation INTERFACE cxx_std_20)

if(MSVC)
    # Header を利用する Target にも UTF-8 Source 指定を伝播する
    target_compile_options(Cue.Foundation INTERFACE /utf-8)
endif()

# 診断の配送・登録状態を一つの実装に集約する。共通 API の利用に Window / File I/O は不要
add_library(Cue.Diagnostics STATIC Private/Diagnostics.cpp)
target_include_directories(Cue.Diagnostics PRIVATE Private)
target_link_libraries(Cue.Diagnostics PUBLIC Cue.Foundation)

# Win32 変換実装は汎用 Foundation から分離する
if(WIN32)
    # 緊急出力は Debug / Development のみ。通常の出力は Host の Sink 設定に従う
    target_sources(Cue.Diagnostics PRIVATE
        $<$<OR:$<CONFIG:Debug>,$<CONFIG:Development>>:${CMAKE_CURRENT_SOURCE_DIR}/Windows/Private/EmergencyOutput.cpp>)
    target_compile_definitions(Cue.Diagnostics PRIVATE
        $<$<OR:$<CONFIG:Debug>,$<CONFIG:Development>>:CUE_DEBUG_OUTPUT=1>)
    add_subdirectory(Windows)
endif()

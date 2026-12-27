# 基礎型を CueRuntime から再公開し、既存の Include パスを維持する
add_library(Cue.Foundation INTERFACE)
target_link_libraries(Cue.Foundation INTERFACE CueRuntime.Foundation)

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

# 用途別の配分は Engine が所有し、独立した CueRuntime は Engine の用途名や Profiler を参照しない
if(NOT _CUE_GAME_SDK_SCRIPT_ONLY)
    add_library(Cue.CpuMemory STATIC Private/CpuMemory.cpp)
    target_include_directories(Cue.CpuMemory PUBLIC Public)
    target_link_libraries(Cue.CpuMemory PUBLIC Cue.Foundation Cue.Memory)
    target_compile_features(Cue.CpuMemory PUBLIC cxx_std_20)
endif()

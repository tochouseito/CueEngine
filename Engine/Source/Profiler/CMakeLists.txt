# 記録と集計だけを提供し、File / ETW / Editor への出力依存を持たない
add_library(Cue.Profiler STATIC Private/Profiler.cpp Private/GpuDiagnostics.cpp)

target_include_directories(Cue.Profiler PUBLIC Public)
target_link_libraries(Cue.Profiler PUBLIC Cue.Foundation Cue.Platform Cue.Memory)
target_compile_features(Cue.Profiler PUBLIC cxx_std_20)

# 開発構成の詳細計測を任意で接続し、通常の Release から Client と Adapter を外す
include("${CMAKE_CURRENT_LIST_DIR}/../../../cmake/CueTracyX.cmake")
# 計測する側は安定した Zone 名だけを渡し、Client と構成の選択はここで管理する
add_library(Cue.Profiler.Zones INTERFACE)
target_include_directories(Cue.Profiler.Zones INTERFACE Public)
if(TARGET Cue.TracyXClient)
    target_link_libraries(Cue.Profiler.Zones INTERFACE "$<$<CONFIG:Debug,Development>:Cue.TracyXClient>")
    target_compile_definitions(Cue.Profiler.Zones INTERFACE "$<$<CONFIG:Debug,Development>:CUE_PROFILE_ZONES=1>")
    # Memory は外部 Client に依存せず、開発計測時だけ成功した Byte 数を集計する
    target_compile_definitions(Cue.Memory PRIVATE "$<$<CONFIG:Debug,Development>:CUE_ENABLE_MEMORY_ACTIVITY=1>")
    target_sources(Cue.Profiler PRIVATE "$<$<CONFIG:Debug,Development>:Private/TracyProfiling.cpp>")
    target_compile_definitions(Cue.Profiler PUBLIC "$<$<CONFIG:Debug,Development>:CUE_ENABLE_TRACYX=1>")
    target_link_libraries(Cue.Profiler PRIVATE "$<$<CONFIG:Debug,Development>:Cue.TracyXClient>")
endif()

# 基本統計の記録と独立して、手動調査だけ詳細な区間 Trace を有効にする
option(CUE_ENABLE_TIMING_TRACE "Enable opt-in frame timing traces" OFF)
if(CUE_ENABLE_TIMING_TRACE)
    target_compile_definitions(Cue.Profiler PUBLIC CUE_ENABLE_TIMING_TRACE=1)
endif()

if(MSVC)
    target_compile_options(Cue.Profiler PRIVATE
        /utf-8
        $<$<CONFIG:Development>:/O2>
        $<$<CONFIG:Development>:/Zi>
    )
endif()

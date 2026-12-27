include_guard(GLOBAL)

# 計測用 Client は明示した TracyX 作業コピーから開発構成へだけ組み込む
option(CUE_ENABLE_MEMORY_ACTIVITY "Track allocator activity in Debug and Development even without TracyX" OFF)
option(CUE_ENABLE_TRACYX "Enable the TracyX client in Debug and Development" OFF)
set(CUE_TRACYX_SOURCE_DIR "" CACHE PATH "Path to the local TracyX source checkout")
if(NOT CUE_ENABLE_TRACYX)
    return()
endif()
# Engine と単独 App のどちらから構成しても、Profiler が Memory の Target を書き換えずに集計を選べる
set(CUE_ENABLE_MEMORY_ACTIVITY ON)
if(NOT WIN32)
    message(FATAL_ERROR "CueEngine's TracyX integration requires Windows")
endif()

foreach(taskFile IN ITEMS public/TracyClient.cpp public/tracy/Tracy.hpp
        tracyx/include/tracyx/LiveFrameBridge.hpp tracyx/src/LiveFrameBridge.cpp)
    if(NOT IS_ABSOLUTE "${CUE_TRACYX_SOURCE_DIR}" OR NOT EXISTS "${CUE_TRACYX_SOURCE_DIR}/${taskFile}")
        message(FATAL_ERROR
            "CUE_TRACYX_SOURCE_DIR must point to a TracyX checkout with LiveFrameBridge (missing ${taskFile})")
    endif()
endforeach()

add_library(Cue.TracyXClient STATIC EXCLUDE_FROM_ALL
    "${CUE_TRACYX_SOURCE_DIR}/public/TracyClient.cpp"
    "${CUE_TRACYX_SOURCE_DIR}/tracyx/src/LiveFrameBridge.cpp")
target_compile_features(Cue.TracyXClient PRIVATE cxx_std_20)
target_include_directories(Cue.TracyXClient SYSTEM PUBLIC
    "${CUE_TRACYX_SOURCE_DIR}/public"
    "${CUE_TRACYX_SOURCE_DIR}/tracyx/include")
target_compile_definitions(Cue.TracyXClient PUBLIC
    TRACY_ENABLE TRACY_ON_DEMAND TRACY_ONLY_LOCALHOST TRACY_NO_BROADCAST TRACY_NO_CRASH_HANDLER)
# 既存の VS の例外・クラッシュ処理を使用し、Viewer はローカル明示接続だけ受け付ける
target_link_libraries(Cue.TracyXClient PRIVATE ws2_32 dbghelp secur32)
if(MSVC)
    target_compile_options(Cue.TracyXClient PRIVATE /utf-8 $<$<CONFIG:Development>:/O2>)
endif()

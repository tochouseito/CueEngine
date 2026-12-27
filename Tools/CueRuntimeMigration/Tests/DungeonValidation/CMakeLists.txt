cmake_minimum_required(VERSION 3.24)
project(DungeonValidation LANGUAGES CXX)

# 既存の Engine、Game の Build 設定や生成済みバイナリには手を触れない
get_filename_component(source "${CMAKE_CURRENT_SOURCE_DIR}/../../../../Engine/Source" ABSOLUTE)
set(originalSource "" CACHE PATH "Dungeon の Assets/Source")
set(migratedSource "" CACHE PATH "移行先の Assets/Source/Native")
set(engineBuild "" CACHE PATH "CueEngine のビルド済みディレクトリ")
set(hostConfig "Development" CACHE STRING "リンクする Engine の構成")
if(NOT WIN32 OR NOT MSVC OR NOT originalSource OR NOT engineBuild)
    message(FATAL_ERROR "VerifyDungeon requires Windows, MSVC, originalSource and engineBuild")
endif()

# Play と同じ DLL 形式の検証、構成判定、Metadata の複写を使う
add_library(DungeonProbe INTERFACE)
target_compile_features(DungeonProbe INTERFACE cxx_std_20)
target_compile_options(DungeonProbe INTERFACE /utf-8 /W4)
foreach(module IN ITEMS ScriptPlay Foundation Foundation/Windows CueRuntime CueRuntime/Memory Script ScriptRuntime
        ScriptRuntime/Windows ScriptData Scene Assets Audio Navigation RenderData Math Platform)
    target_include_directories(DungeonProbe INTERFACE "${source}/${module}/Public")
endforeach()

set(packages "${source}/../../ThirdParty/vcpkg_installed/x64-windows")
if(hostConfig STREQUAL "Debug")
    string(APPEND packages "/debug")
endif()
foreach(module IN ITEMS ScriptPlay ScriptRuntime/Windows ScriptRuntime Scene Assets Jobs Foundation Foundation/Windows
        ScriptData Platform CueRuntime/Memory)
    target_link_directories(DungeonProbe INTERFACE "${engineBuild}/Engine/Source/${module}/${hostConfig}")
endforeach()
target_link_directories(DungeonProbe INTERFACE "${packages}/lib")
target_link_libraries(DungeonProbe INTERFACE Cue.ScriptRuntime.Windows Cue.ScriptRuntime Cue.Foundation.Windows
    Cue.Scene Cue.Assets Cue.Jobs Cue.CpuMemory Cue.ScriptData Cue.Platform Cue.Memory Cue.Diagnostics
    meshoptimizer vorbisfile vorbis ogg)
function(add_dungeon_probe target)
    add_executable(${target} ${ARGN} ${target}.cpp)
    target_link_libraries(${target} PRIVATE DungeonProbe)
    foreach(name IN ITEMS vorbisfile vorbis ogg)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${packages}/bin/${name}.dll" "$<TARGET_FILE_DIR:${target}>"
            VERBATIM)
    endforeach()
endfunction()

add_dungeon_probe(DescribeDungeon)
add_dungeon_probe(PlayCampaign EXCLUDE_FROM_ALL)
target_link_libraries(PlayCampaign PRIVATE Cue.ScriptPlay Psapi)

# 新旧ソースには同名のシンボルがあるため、個別にリンクして同じファイルを読み書きする
function(add_checkpoint_test target directory)
    add_executable(${target} Checkpoint.cpp "${directory}/DungeonStorage.cpp")
    target_include_directories(${target} PRIVATE "${directory}")
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_options(${target} PRIVATE /utf-8 /W4)
endfunction()

add_checkpoint_test(OriginalStorage "${originalSource}")
if(migratedSource)
    add_checkpoint_test(MigratedStorage "${migratedSource}")
endif()

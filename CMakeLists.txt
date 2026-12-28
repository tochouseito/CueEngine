cmake_minimum_required(VERSION 4.2.0)

include("${CMAKE_CURRENT_LIST_DIR}/cmake/CueGameSolution.cmake")
project("${CUE_SOLUTION_NAME}" LANGUAGES CXX)

include("${PROJECT_SOURCE_DIR}/cmake/CueVersion.cmake")

# Debug は Debug Runtime、Development と Release は Release Runtime を使う
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

    # 各 C++ Target の Source を MSVC で並列 Compile する
    add_compile_options(/MP)
endif()

# Test の有無を BUILD_TESTING で切り替え、Source の構成は共通に保つ
include(CTest)

# 手動の性能調査 Tool は通常 Build から分離し、明示した構成だけに追加する
option(CUE_BUILD_PERFORMANCE_TOOLS "Build manual performance investigation tools" OFF)
if(CUE_BUILD_PERFORMANCE_TOOLS AND NOT BUILD_TESTING)
    message(FATAL_ERROR "CUE_BUILD_PERFORMANCE_TOOLS requires BUILD_TESTING=ON")
endif()

add_subdirectory(Engine/Source)

include("${PROJECT_SOURCE_DIR}/cmake/CueHub.cmake")

# Editor は PlayHost と AssetCooker を依存先として持つ。単独の確認用 Host と Hub 用 Tool は明示時に作る
if(WIN32)
    set_target_properties(CueWindowsHost CueProjectTool PROPERTIES
        EXCLUDE_FROM_ALL TRUE
        EXCLUDE_FROM_DEFAULT_BUILD TRUE
    )
endif()

if(BUILD_TESTING)
    add_subdirectory(Engine/Tests)
    add_subdirectory(Samples/EcsComposition)

    # Directory ごと除外すると Visual Studio から個別に選べなくなるため、実体の Target 単位で分ける
    add_custom_target(CueAllTests)
    foreach(taskDirectory IN ITEMS Engine/Tests Samples/EcsComposition)
        get_property(taskTargets DIRECTORY "${taskDirectory}" PROPERTY BUILDSYSTEM_TARGETS)
        foreach(taskTarget IN LISTS taskTargets)
            get_target_property(taskType ${taskTarget} TYPE)
            if(NOT taskType MATCHES "^(EXECUTABLE|SHARED_LIBRARY|MODULE_LIBRARY|STATIC_LIBRARY|OBJECT_LIBRARY)$")
                continue()
            endif()
            set_target_properties(${taskTarget} PROPERTIES
                EXCLUDE_FROM_ALL TRUE
                EXCLUDE_FROM_DEFAULT_BUILD TRUE
            )
            # テストの数だけ大きな .ilk が残らないようにする。Host の差分リンクは維持する
            if(MSVC AND taskType MATCHES "^(EXECUTABLE|SHARED_LIBRARY|MODULE_LIBRARY)$")
                target_link_options(${taskTarget} PRIVATE /INCREMENTAL:NO)
            endif()
            add_dependencies(CueAllTests ${taskTarget})
        endforeach()
    endforeach()
    if(WIN32)
        # CMake や PowerShell を直接起動するテストからも参照される
        add_dependencies(CueAllTests CueEditorHost CueProjectTool)
    endif()
endif()

cue_set_game_solution_startup()

# Executable の出力 Directory を集め、並列 Build でも同じ DLL を競合して Copy しない
function(cue_collect_pix_outputs a_directory)
    get_property(taskTargets DIRECTORY "${a_directory}" PROPERTY BUILDSYSTEM_TARGETS)
    get_property(taskGameApp GLOBAL PROPERTY CUE_CONFIGURED_GAME_APP_TARGET)
    foreach(taskTarget IN LISTS taskTargets)
        get_target_property(taskType ${taskTarget} TYPE)
        # 製品 Project は PackageInputs より前に専用 Target で PIX を配置する
        if(taskType STREQUAL "EXECUTABLE" AND NOT taskTarget STREQUAL taskGameApp)
            add_dependencies(${taskTarget} Cue.PixRuntime)
            get_target_property(taskOutput ${taskTarget} RUNTIME_OUTPUT_DIRECTORY)
            if(NOT taskOutput)
                get_target_property(taskBinary ${taskTarget} BINARY_DIR)
                set(taskOutput "${taskBinary}/$<CONFIG>")
            endif()
            set_property(GLOBAL APPEND PROPERTY CUE_PIX_OUTPUT_DIRECTORIES "${taskOutput}")
        endif()
    endforeach()
    get_property(taskChildren DIRECTORY "${a_directory}" PROPERTY SUBDIRECTORIES)
    foreach(taskChild IN LISTS taskChildren)
        cue_collect_pix_outputs("${taskChild}")
    endforeach()
endfunction()
# DX12 を構成しない Platform では Windows 固有の配布 Target を追加しない
if(TARGET Cue.WinPixEventRuntime)
    add_custom_target(Cue.PixRuntime ALL)
    cue_collect_pix_outputs("${PROJECT_SOURCE_DIR}")
    get_property(taskPixOutputs GLOBAL PROPERTY CUE_PIX_OUTPUT_DIRECTORIES)
    list(REMOVE_DUPLICATES taskPixOutputs)
    foreach(taskOutput IN LISTS taskPixOutputs)
        add_custom_command(TARGET Cue.PixRuntime POST_BUILD
            COMMAND "${CMAKE_COMMAND}"
                "-DCUE_PIX_CONFIGURATION=$<CONFIG>"
                "-DCUE_PIX_SOURCE=$<TARGET_FILE:Cue.WinPixEventRuntime>"
                "-DCUE_PIX_LICENSE_DIRECTORY=${PROJECT_SOURCE_DIR}/ThirdParty/Licenses"
                "-DCUE_PIX_OUTPUT_DIRECTORY=${taskOutput}"
                -P "${PROJECT_SOURCE_DIR}/cmake/CopyPixRuntime.cmake"
            VERBATIM
        )
    endforeach()
endif()

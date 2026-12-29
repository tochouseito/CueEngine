# 出力形式と起動入口は Windows 実装の登録情報に閉じる
set_property(GLOBAL APPEND PROPERTY CUE_GAME_SUPPORTED_PLATFORMS Windows)
set_property(GLOBAL PROPERTY CUE_GAME_Windows_ARCHITECTURES x64)
set_property(GLOBAL PROPERTY CUE_GAME_Windows_PROVIDER cue_validate_windows_game_toolchain)
set_property(GLOBAL PROPERTY CUE_GAME_Windows_MODULE_SUFFIX .dll)
set_property(GLOBAL PROPERTY CUE_GAME_Windows_STATIC_SUFFIX .lib)
set_property(GLOBAL PROPERTY CUE_GAME_Windows_APPLICATION_SUFFIX .exe)
set_property(GLOBAL PROPERTY CUE_GAME_Windows_HOST_TARGET Cue.GameHost.Windows)
set_property(GLOBAL PROPERTY CUE_GAME_Windows_MAIN_SOURCE "${CMAKE_CURRENT_LIST_DIR}/../../Engine/Source/GameHost/Windows/Main.cpp")
set_property(GLOBAL PROPERTY CUE_GAME_Windows_APPLICATION_FACTORY cue_add_windows_game_application)
set_property(GLOBAL PROPERTY CUE_GAME_Windows_RUNTIME_FILES
    "$<TARGET_FILE_NAME:Vorbis::vorbisfile>"
    "$<TARGET_FILE_NAME:Vorbis::vorbis>"
    "$<TARGET_FILE_NAME:Ogg::ogg>"
    "$<$<NOT:$<CONFIG:Release>>:WinPixEventRuntime.dll>")
set_property(GLOBAL PROPERTY CUE_GAME_Windows_LICENSE_FILES
    "Jolt-MIT.txt"
    "LibVorbis-BSD-3-Clause.txt"
    "LibOgg-BSD-3-Clause.txt"
    "$<$<NOT:$<CONFIG:Release>>:WinPixEventRuntime-MIT.txt>"
    "$<$<NOT:$<CONFIG:Release>>:WinPixEventRuntime-ThirdPartyNotices.txt>")

# Editor を実行する OS と別に、選択した出力対象とコンパイラの一致を検証する
function(cue_validate_windows_game_toolchain)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Windows" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8
       OR (DEFINED CMAKE_GENERATOR_PLATFORM AND NOT CMAKE_GENERATOR_PLATFORM STREQUAL ""
           AND NOT CMAKE_GENERATOR_PLATFORM STREQUAL "x64")
       OR (DEFINED CMAKE_CXX_COMPILER_ARCHITECTURE_ID AND NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL ""
           AND NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64"))
        message(FATAL_ERROR "The selected Windows/x64 game target requires a compatible Windows x64 toolchain")
    endif()
endfunction()

# 静的なゲーム登録を持つ Windows アプリを生成し、Editor / Play DLL に依存させない
function(cue_add_windows_game_application a_target a_gameStatic a_runtimeDirectory)
    get_property(taskMain GLOBAL PROPERTY CUE_GAME_Windows_MAIN_SOURCE)
    if(NOT TARGET Cue.GameHost.Windows OR NOT EXISTS "${taskMain}")
        message(FATAL_ERROR "The selected Windows game host is not available")
    endif()
    add_executable(${a_target} WIN32 "${taskMain}")
    cue_game_link_library(${a_target} Cue.GameHost.Windows)
    target_link_libraries(${a_target} PRIVATE ${a_gameStatic})
    target_compile_features(${a_target} PRIVATE cxx_std_20)
    target_compile_definitions(${a_target} PRIVATE
        CUE_GAME_PLATFORM="${_CUE_GAME_PLATFORM}"
        CUE_GAME_ARCHITECTURE="${_CUE_GAME_ARCHITECTURE}"
        CUE_GAME_CONFIGURATION="$<CONFIG>"
        $<$<CONFIG:Release>:CUE_SHIPPING=1>)
    set_target_properties(${a_target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${a_runtimeDirectory}"
        PREFIX "" SUFFIX ".exe"
        DEBUG_POSTFIX "" DEVELOPMENT_POSTFIX "" RELEASE_POSTFIX "")
    if(MSVC)
        target_compile_options(${a_target} PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
        target_link_options(${a_target} PRIVATE $<$<CONFIG:Development>:/DEBUG>)
    endif()
    # 明示した計測用 App には静的 Link した Client の Notice を収録する
    if(TARGET Cue.TracyXClient)
        set_property(GLOBAL APPEND PROPERTY CUE_GAME_Windows_LICENSE_FILES
            "$<$<CONFIG:Debug,Development>:TracyX-BSD-3-Clause.txt>"
            "$<$<CONFIG:Debug,Development>:TracyX-libbacktrace.txt>")
    endif()
    # 静的 Link する骨格アニメーションの Notice を製品 App に含める
    if(TARGET Cue.Animation)
        set_property(GLOBAL APPEND PROPERTY CUE_GAME_Windows_LICENSE_FILES "OzzAnimation-MIT.txt")
    endif()
    set(taskExtraFiles "")
    if(TARGET Cue.Text.freetype)
        set(taskFont "NotoSansJP-VariableFont_wght.ttf")
        set_property(GLOBAL APPEND PROPERTY CUE_GAME_Windows_RUNTIME_FILES
            "$<TARGET_FILE_NAME:Cue.Text.freetype>" "$<TARGET_FILE_NAME:Cue.Text.harfbuzz>"
            "EngineResources/Fonts/${taskFont}")
        set_property(GLOBAL APPEND PROPERTY CUE_GAME_Windows_LICENSE_FILES
            "FreeType-FTL.txt" "HarfBuzz-MIT.txt" "NotoSansJP-OFL.txt" "RecastNavigation-zlib.txt"
            "Meshoptimizer-MIT.txt")
        list(APPEND taskExtraFiles
            COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${a_target}>/EngineResources/Fonts"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../ThirdParty/Fonts/${taskFont}"
                "$<TARGET_FILE_DIR:${a_target}>/EngineResources/Fonts/"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE:Cue.Text.freetype>" "$<TARGET_FILE:Cue.Text.harfbuzz>" "$<TARGET_FILE_DIR:${a_target}>")
    endif()
    # 構成に応じて PIX を配置する。DXC は Cook 用 Tool として使う
    get_filename_component(taskSdkRoot "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../.." ABSOLUTE)
    add_custom_target(${a_target}.ProductRuntime
        ${taskExtraFiles}
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${a_target}>"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:Vorbis::vorbisfile>" "$<TARGET_FILE:Vorbis::vorbis>" "$<TARGET_FILE:Ogg::ogg>"
            "$<TARGET_FILE_DIR:${a_target}>"
        COMMAND "${CMAKE_COMMAND}"
            "-DCUE_PIX_CONFIGURATION=$<CONFIG>"
            "-DCUE_PIX_SOURCE=$<TARGET_FILE:Cue.WinPixEventRuntime>"
            "-DCUE_PIX_LICENSE_DIRECTORY=${taskSdkRoot}/ThirdParty/Licenses"
            "-DCUE_PIX_OUTPUT_DIRECTORY=$<TARGET_FILE_DIR:${a_target}>"
            -P "${taskSdkRoot}/cmake/CopyPixRuntime.cmake"
        VERBATIM)
endfunction()

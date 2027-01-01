include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/CueGameLibraries.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/CueGamePlatforms.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/CueSemVer.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/CueGameScripts.cmake")

# Editor の起動・Build だけでは Sample を選ばず、明示した Project の契約だけを処理する
set(CUE_GAME_PROJECT ""
    CACHE FILEPATH "Cue project whose game module is built with the engine")

# C++ Project Parser と同じ、File 名にも利用できる Target 識別子へ制限する
function(cue_validate_game_target a_target)
    string(LENGTH "${a_target}" taskLength)
    string(TOLOWER "${a_target}" taskLower)
    set(taskReserved all all_build zero_check install clean test help package package_source rebuild
        edit_cache rebuild_cache run_tests con prn aux nul)
    if(taskLength GREATER 128 OR NOT "${a_target}" MATCHES "^[A-Za-z_][A-Za-z0-9_-]*$"
       OR taskLower IN_LIST taskReserved OR taskLower MATCHES "^(com|lpt)[1-9]$")
        message(FATAL_ERROR "Cue gameTarget is invalid: ${a_target}")
    endif()
endfunction()

# CMake の List / Generator Expression として再解釈される配置を受け付けない
function(cue_validate_build_path a_path)
    if("${a_path}" MATCHES ";|\\$<")
        message(FATAL_ERROR "Cue build paths cannot contain a semicolon or a generator expression: ${a_path}")
    endif()
endfunction()

# file(STRINGS) が不正 Byte を除去する前に、元の UTF-8 を過長表現 / Surrogate も含めて検証する
function(cue_validate_project_utf8 a_hex)
    string(REGEX MATCHALL ".." taskBytes "${a_hex}")
    set(taskRemaining 0)
    set(taskMinimum 128)
    set(taskMaximum 191)
    foreach(taskHex IN LISTS taskBytes)
        math(EXPR taskByte "0x${taskHex}")
        if(taskRemaining GREATER 0)
            if(taskByte LESS taskMinimum OR taskByte GREATER taskMaximum)
                message(FATAL_ERROR "Cue project is not valid UTF-8")
            endif()
            math(EXPR taskRemaining "${taskRemaining} - 1")
            set(taskMinimum 128)
            set(taskMaximum 191)
        elseif(taskByte EQUAL 0)
            message(FATAL_ERROR "Cue project contains a NUL byte")
        elseif(taskByte LESS 128)
            continue()
        elseif(taskByte GREATER_EQUAL 194 AND taskByte LESS_EQUAL 223)
            set(taskRemaining 1)
        elseif(taskByte GREATER_EQUAL 224 AND taskByte LESS_EQUAL 239)
            set(taskRemaining 2)
            if(taskByte EQUAL 224)
                set(taskMinimum 160)
            elseif(taskByte EQUAL 237)
                set(taskMaximum 159)
            endif()
        elseif(taskByte GREATER_EQUAL 240 AND taskByte LESS_EQUAL 244)
            set(taskRemaining 3)
            if(taskByte EQUAL 240)
                set(taskMinimum 144)
            elseif(taskByte EQUAL 244)
                set(taskMaximum 143)
            endif()
        else()
            message(FATAL_ERROR "Cue project is not valid UTF-8")
        endif()
    endforeach()
    if(NOT taskRemaining EQUAL 0)
        message(FATAL_ERROR "Cue project has an incomplete UTF-8 sequence")
    endif()
endfunction()

# 既存の親も含め Link / Junction を越える Build 出力を拒否する
function(cue_validate_real_path a_path)
    # CMake 4.2 の Windows Unicode Path で file(REAL_PATH) / cmake_path が異常終了するため旧 API を使う
    get_filename_component(taskPath "${a_path}" ABSOLUTE)
    while(NOT EXISTS "${taskPath}")
        get_filename_component(taskParent "${taskPath}" DIRECTORY)
        if(taskParent STREQUAL taskPath OR taskParent STREQUAL "")
            message(FATAL_ERROR "Cue build path has no existing parent: ${a_path}")
        endif()
        set(taskPath "${taskParent}")
    endwhile()
    get_filename_component(taskReal "${taskPath}" REALPATH)
    string(TOLOWER "${taskPath}" taskExpected)
    string(TOLOWER "${taskReal}" taskActual)
    if(NOT taskActual STREQUAL taskExpected)
        message(FATAL_ERROR "Cue build path traverses a link or junction: ${a_path}")
    endif()
endfunction()

# Directory 境界付きの Prefix を比較する。Windows の大小文字だけを同一視する
function(cue_path_is_within a_root a_path a_output)
    get_filename_component(taskRoot "${a_root}" ABSOLUTE)
    get_filename_component(taskPath "${a_path}" ABSOLUTE)
    string(TOLOWER "${taskRoot}" taskRoot)
    string(TOLOWER "${taskPath}" taskPath)
    string(REGEX REPLACE "/+$" "" taskRoot "${taskRoot}")
    string(FIND "${taskPath}/" "${taskRoot}/" taskPosition)
    if(taskPosition EQUAL 0)
        set(${a_output} TRUE PARENT_SCOPE)
    else()
        set(${a_output} FALSE PARENT_SCOPE)
    endif()
endfunction()

# 生成先の途中に存在する通常 File や Link を、書込みより前に検出する
function(cue_validate_generated_directory a_path)
    if(EXISTS "${a_path}" AND NOT IS_DIRECTORY "${a_path}")
        message(FATAL_ERROR "Cue generated directory is a regular file: ${a_path}")
    endif()
    cue_validate_real_path("${a_path}")
endfunction()

# 保存用相対 Directory を Project Root 内へ解決する。Source / Content は既存 Directory が必要
function(cue_resolve_project_directory a_root a_relative a_key a_output)
    cue_validate_build_path("${a_relative}")
    if(IS_ABSOLUTE "${a_relative}" OR "${a_relative}" MATCHES ":")
        message(FATAL_ERROR "Cue ${a_key} must be relative: ${a_relative}")
    endif()
    get_filename_component(taskPath "${a_root}/${a_relative}" ABSOLUTE)
    if(taskPath MATCHES "(^|/)[^/]*[. ](/|$)")
        message(FATAL_ERROR "Cue directory uses a Windows trailing-dot/space alias: ${a_relative}")
    endif()
    cue_path_is_within("${a_root}" "${taskPath}" taskInside)
    if(NOT taskInside OR NOT IS_DIRECTORY "${taskPath}")
        message(FATAL_ERROR "Cue ${a_key} is not an existing project directory: ${a_relative}")
    endif()
    cue_validate_real_path("${taskPath}")
    set(${a_output} "${taskPath}" PARENT_SCOPE)
endfunction()

# Source の一覧と依存はゲーム側 CMake の一箇所に置き、DLL / Static に共用する
function(_cue_link_runtime_module a_target)
    cmake_parse_arguments(PARSE_ARGV 1 taskGame "" "" "SOURCES;LIBRARIES")
    cue_validate_game_target("${a_target}")
    if(NOT DEFINED _CUE_GAME_TARGET OR NOT "${a_target}" STREQUAL "${_CUE_GAME_TARGET}")
        message(FATAL_ERROR "Cue game CMake target does not match gameTarget: ${a_target}")
    endif()
    if(taskGame_UNPARSED_ARGUMENTS OR NOT taskGame_SOURCES OR TARGET "${a_target}" OR TARGET "${a_target}.Static")
        message(FATAL_ERROR "Cue game module declaration is invalid or duplicated: ${a_target}")
    endif()
    add_library(${a_target} SHARED ${taskGame_SOURCES})
    add_library(${a_target}.Static STATIC ${taskGame_SOURCES})
    foreach(taskTarget IN ITEMS ${a_target} ${a_target}.Static)
        cue_game_link_library(${taskTarget} Cue.Script)
        if(taskGame_LIBRARIES)
            target_link_libraries(${taskTarget} PRIVATE ${taskGame_LIBRARIES})
        endif()
        target_compile_features(${taskTarget} PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(${taskTarget} PRIVATE /utf-8 $<$<CONFIG:Development>:/O2> $<$<CONFIG:Development>:/Zi>)
        endif()
    endforeach()
    set_target_properties(${a_target} PROPERTIES
        OUTPUT_NAME "${a_target}"
        PREFIX ""
        SUFFIX "${_CUE_GAME_MODULE_SUFFIX}"
        DEBUG_POSTFIX ""
        DEVELOPMENT_POSTFIX ""
        RELEASE_POSTFIX ""
        ARCHIVE_OUTPUT_NAME "${a_target}Import"
        RUNTIME_OUTPUT_DIRECTORY "${_CUE_GAME_OUTPUT}/$<CONFIG>/Runtime"
        ARCHIVE_OUTPUT_DIRECTORY "${_CUE_GAME_OUTPUT}/$<CONFIG>/Libraries"
        LIBRARY_OUTPUT_DIRECTORY "${_CUE_GAME_OUTPUT}/$<CONFIG>/Runtime"
        PDB_OUTPUT_DIRECTORY "${_CUE_GAME_OUTPUT}/$<CONFIG>/Runtime"
        PDB_NAME "${a_target}"
    )
    if(MSVC)
        # 開発 DLL の構成と同じ PDB を隣接配置し、製品 Static の配布契約とは分離する
        target_compile_options(${a_target} PRIVATE /Zi)
        target_link_options(${a_target} PRIVATE /DEBUG:FULL)
    endif()
    set_target_properties(${a_target}.Static PROPERTIES
        OUTPUT_NAME "${a_target}Static"
        PREFIX ""
        SUFFIX "${_CUE_GAME_STATIC_SUFFIX}"
        DEBUG_POSTFIX ""
        DEVELOPMENT_POSTFIX ""
        RELEASE_POSTFIX ""
        ARCHIVE_OUTPUT_DIRECTORY "${_CUE_GAME_OUTPUT}/$<CONFIG>/Libraries"
    )
endfunction()

# 選択した .cueproj だけを Build Graph に取り込む。未指定 / gameTarget のない旧 Project はゲームを追加しない
function(cue_add_game_project a_file)
    cmake_parse_arguments(PARSE_ARGV 1 taskProject "NO_APP" "" "")
    if(taskProject_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "Unsupported Cue game project options")
    endif()
    if("${a_file}" STREQUAL "")
        return()
    endif()
    cue_validate_build_path("${a_file}")
    get_filename_component(taskFile "${a_file}" ABSOLUTE BASE_DIR "${PROJECT_SOURCE_DIR}")
    if(NOT EXISTS "${taskFile}" OR IS_DIRECTORY "${taskFile}" OR NOT taskFile MATCHES "\\.cueproj$")
        message(FATAL_ERROR "Cue project file is missing or invalid: ${taskFile}")
    endif()
    cue_validate_real_path("${taskFile}")
    file(SIZE "${taskFile}" taskSize)
    if(taskSize GREATER 65536)
        message(FATAL_ERROR "Cue project exceeds 64 KiB: ${taskFile}")
    endif()
    file(READ "${taskFile}" taskHex HEX)
    cue_validate_project_utf8("${taskHex}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${taskFile}")
    file(STRINGS "${taskFile}" taskLines ENCODING UTF-8)
    set(taskKnown formatVersion projectId name applicationName sourceRoot contentRoot startupScene gameTarget
        engineVersion scriptMode)
    set(taskSeen)
    foreach(taskLine IN LISTS taskLines)
        string(STRIP "${taskLine}" taskLine)
        if(taskLine STREQUAL "" OR taskLine MATCHES "^#")
            continue()
        endif()
        if(NOT taskLine MATCHES "^([^=]+)=(.*)$")
            message(FATAL_ERROR "Cue project line is invalid: ${taskFile}")
        endif()
        string(STRIP "${CMAKE_MATCH_1}" taskKey)
        string(STRIP "${CMAKE_MATCH_2}" taskValue)
        if(NOT taskKey IN_LIST taskKnown OR taskKey IN_LIST taskSeen OR taskValue STREQUAL "")
            message(FATAL_ERROR "Cue project key is invalid or duplicated: ${taskKey}")
        endif()
        list(APPEND taskSeen "${taskKey}")
        set("task_${taskKey}" "${taskValue}")
    endforeach()
    foreach(taskKey IN ITEMS formatVersion projectId name applicationName sourceRoot contentRoot)
        if(NOT taskKey IN_LIST taskSeen)
            message(FATAL_ERROR "Cue project key is missing: ${taskKey}")
        endif()
    endforeach()
    if(NOT task_formatVersion STREQUAL "1" AND NOT task_formatVersion STREQUAL "2")
        message(FATAL_ERROR "Cue project formatVersion is unsupported: ${task_formatVersion}")
    endif()
    if(task_formatVersion STREQUAL "2")
        if(NOT DEFINED task_engineVersion)
            message(FATAL_ERROR "Cue project engineVersion is required for formatVersion 2")
        endif()
        cue_validate_engine_version("${task_engineVersion}")
        if(NOT DEFINED CUE_ENGINE_VERSION OR NOT task_engineVersion STREQUAL CUE_ENGINE_VERSION)
            message(FATAL_ERROR "Cue project engineVersion does not match this Engine: ${task_engineVersion}")
        endif()
    elseif(DEFINED task_engineVersion)
        message(FATAL_ERROR "Cue engineVersion requires formatVersion 2")
    endif()
    # 旧 Project は登録・移行専用。ユーザーの Source/CMakeLists.txt を実行する前に停止する
    if(NOT "scriptMode" IN_LIST taskSeen OR task_scriptMode STREQUAL "native-cpp")
        message(FATAL_ERROR "CueRuntime migration required. Open the original with its previous SDK or migrate a copy.")
    elseif(NOT task_scriptMode STREQUAL "cue-runtime")
        message(FATAL_ERROR "Cue project scriptMode is unsupported: ${task_scriptMode}")
    endif()
    string(LENGTH "${task_projectId}" taskIdLength)
    if(NOT taskIdLength EQUAL 36)
        message(FATAL_ERROR "Cue projectId is invalid")
    endif()
    string(REPLACE "-" "" taskIdDigits "${task_projectId}")
    string(LENGTH "${taskIdDigits}" taskIdDigitsLength)
    set(taskIdSeparators "")
    foreach(taskIndex IN ITEMS 8 13 18 23)
        string(SUBSTRING "${task_projectId}" ${taskIndex} 1 taskIdSeparator)
        string(APPEND taskIdSeparators "${taskIdSeparator}")
    endforeach()
    if(NOT taskIdDigitsLength EQUAL 32 OR NOT taskIdSeparators STREQUAL "----"
       OR NOT taskIdDigits MATCHES "^[0-9a-fA-F]+$" OR taskIdDigits STREQUAL "00000000000000000000000000000000")
        message(FATAL_ERROR "Cue projectId is invalid")
    endif()
    if(NOT DEFINED task_gameTarget)
        return()
    endif()
    cue_validate_game_target("${task_gameTarget}")
    if(NOT "${CUE_GAME_SOLUTION_NAME}" STREQUAL "" AND
       NOT "${CUE_GAME_SOLUTION_NAME}" STREQUAL "${task_applicationName}")
        message(FATAL_ERROR "Cue game solution name does not match the project's applicationName")
    endif()
    cue_select_game_build_target()
    get_filename_component(taskRoot "${taskFile}" DIRECTORY)
    cue_resolve_project_directory("${taskRoot}" "${task_sourceRoot}" sourceRoot taskSource)
    cue_resolve_project_directory("${taskRoot}" "${task_contentRoot}" contentRoot taskContent)
    if(NOT EXISTS "${taskSource}/CMakeLists.txt" OR IS_DIRECTORY "${taskSource}/CMakeLists.txt")
        message(FATAL_ERROR "Cue Source/CMakeLists.txt is missing: ${taskSource}")
    endif()
    cue_validate_real_path("${taskSource}/CMakeLists.txt")
    set(taskBuild "${taskRoot}/Build")
    set(taskIntermediate "${taskRoot}/Intermediate")
    foreach(taskOutput IN ITEMS "${taskBuild}" "${taskIntermediate}")
        cue_validate_generated_directory("${taskOutput}")
        foreach(taskInput IN ITEMS "${taskSource}" "${taskContent}")
            cue_path_is_within("${taskInput}" "${taskOutput}" taskOutputInside)
            cue_path_is_within("${taskOutput}" "${taskInput}" taskInputInside)
            if(taskOutputInside OR taskInputInside)
                message(FATAL_ERROR "Cue generated directories overlap Source / Content: ${taskOutput}")
            endif()
        endforeach()
    endforeach()
    string(SHA256 taskBuildHash "${CMAKE_BINARY_DIR}")
    string(SUBSTRING "${taskBuildHash}" 0 16 taskBuildHash)
    set(taskBinary "${taskIntermediate}/Build/${taskBuildHash}")
    cue_validate_generated_directory("${taskBinary}")
    set(_CUE_GAME_TARGET "${task_gameTarget}")
    set(_CUE_GAME_OUTPUT "${taskBuild}/${_CUE_GAME_PLATFORM}/${_CUE_GAME_ARCHITECTURE}")
    set(taskConfigurations ${CMAKE_CONFIGURATION_TYPES})
    if(NOT taskConfigurations)
        set(taskConfigurations "${CMAKE_BUILD_TYPE}")
    endif()
    foreach(taskConfiguration IN LISTS taskConfigurations)
        if(NOT taskConfiguration MATCHES "^(Debug|Development|Release)$")
            message(FATAL_ERROR "Cue game configuration is unsupported: ${taskConfiguration}")
        endif()
        cue_validate_generated_directory("${_CUE_GAME_OUTPUT}/${taskConfiguration}/Runtime")
        cue_validate_generated_directory("${_CUE_GAME_OUTPUT}/${taskConfiguration}/Libraries")
        cue_validate_generated_directory("${taskBinary}/Manifest/${taskConfiguration}")
    endforeach()
    add_subdirectory("${taskSource}" "${taskBinary}")
    if(NOT TARGET "${task_gameTarget}" OR NOT TARGET "${task_gameTarget}.Static"
       OR NOT TARGET "${task_gameTarget}.CueRuntime")
        message(FATAL_ERROR "Cue gameTarget is not declared by Source/CMakeLists.txt: ${task_gameTarget}")
    endif()
    get_target_property(taskDynamicType "${task_gameTarget}" TYPE)
    get_target_property(taskStaticType "${task_gameTarget}.Static" TYPE)
    if(NOT taskDynamicType STREQUAL "SHARED_LIBRARY" OR NOT taskStaticType STREQUAL "STATIC_LIBRARY")
        message(FATAL_ERROR "Cue gameTarget must provide a shared module and a static library")
    endif()
    get_target_property(taskScriptInputs "${task_gameTarget}" CUE_SCRIPT_INPUTS_SHA256)
    if(NOT taskScriptInputs)
        message(FATAL_ERROR "Cue game target is missing its script input digest")
    endif()
    string(CONCAT taskManifest
        "formatVersion=2\nprojectId=${task_projectId}\ngameTarget=${task_gameTarget}\nconfiguration=$<CONFIG>\n"
        "platform=${_CUE_GAME_PLATFORM}\narchitecture=${_CUE_GAME_ARCHITECTURE}\nabiVersion=1\n"
        "module=Runtime/${task_gameTarget}${_CUE_GAME_MODULE_SUFFIX}\n"
        "staticLibrary=Libraries/${task_gameTarget}Static${_CUE_GAME_STATIC_SUFFIX}\n"
        "scriptInputsSha256=${taskScriptInputs}\n")
    file(GENERATE OUTPUT "${taskBinary}/Manifest/$<CONFIG>/GameModule.cuebuild" CONTENT "${taskManifest}")
    # 両方の Link 成功後だけ、Hash 付き Manifest を原子的に公開する
    add_custom_target(Cue.GameProjectBuild ALL
        COMMAND "${CMAKE_COMMAND}"
            "-DCUE_MANIFEST_TEMPLATE=${taskBinary}/Manifest/$<CONFIG>/GameModule.cuebuild"
            "-DCUE_MANIFEST_OUTPUT=${_CUE_GAME_OUTPUT}/$<CONFIG>/GameModule.cuebuild"
            "-DCUE_GAME_MODULE=$<TARGET_FILE:${task_gameTarget}>"
            "-DCUE_GAME_STATIC=$<TARGET_FILE:${task_gameTarget}.Static>"
            "-DCUE_EXPECTED_MODULE=${_CUE_GAME_OUTPUT}/$<CONFIG>/Runtime/${task_gameTarget}${_CUE_GAME_MODULE_SUFFIX}"
            "-DCUE_EXPECTED_STATIC=${_CUE_GAME_OUTPUT}/$<CONFIG>/Libraries/${task_gameTarget}Static${_CUE_GAME_STATIC_SUFFIX}"
            -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PublishGameModule.cmake"
        DEPENDS ${task_gameTarget} ${task_gameTarget}.Static
        VERBATIM
    )
    set_property(GLOBAL PROPERTY CUE_CONFIGURED_GAME_TARGET "${task_gameTarget}")
    set_property(GLOBAL PROPERTY CUE_CONFIGURED_GAME_PROJECT "${taskFile}")
    set_property(GLOBAL PROPERTY CUE_CONFIGURED_GAME_PROJECT_ID "${task_projectId}")
    # Scene を持たない旧 Project は従来どおり DLL / Static だけを作る
    if(taskProject_NO_APP OR NOT DEFINED task_startupScene)
        message(STATUS "Cue project has no startupScene; only the game module is generated")
        return()
    endif()
    cue_load_game_app_settings("${taskRoot}" "${task_name}" "${task_applicationName}"
                               taskTitle taskExe taskGpuTextureBudgetMiB taskLightingMode
                               taskUseScreenEdgeLod taskUseBillboardLod taskVignette taskPostProcess taskDisplay
                               taskMaxQueued taskCpuCacheMiB taskSceneResources)
    cue_add_game_app("${taskRoot}" "${taskContent}" "${taskBinary}" "${task_projectId}"
                        "${task_gameTarget}" "${task_applicationName}" "${taskTitle}" "${taskExe}"
                        "${task_startupScene}" "${taskGpuTextureBudgetMiB}" "${taskLightingMode}"
                        "${taskUseScreenEdgeLod}" "${taskUseBillboardLod}" "${taskVignette}" "${taskPostProcess}" "${taskDisplay}"
                        "${taskMaxQueued}" "${taskCpuCacheMiB}" "${taskSceneResources}")
endfunction()

# Editor と同じ Project の設定を読み、旧形式や未指定の項目を既定値で補う
function(cue_load_game_app_settings a_root a_defaultTitle a_defaultExe a_title a_exe a_gpuTextureBudgetMiB a_lightingMode
         a_useScreenEdgeLod a_useBillboardLod a_vignette a_postProcess a_display a_maxQueued a_cpuCacheMiB a_sceneResources)
    set(taskTitle "${a_defaultTitle}")
    set(taskExe "${a_defaultExe}")
    set(taskGpuTextureBudgetMiB 256)
    set(taskMaxQueued 256)
    set(taskCpuCacheMiB 64)
    set(taskSceneResources "")
    set(taskLightingMode forward)
    set(taskUseScreenEdgeLod false)
    set(taskUseBillboardLod false)
    set(taskVignette false)
    set(taskDisplay "")
    set(taskPostProcess "")
    # 初回の作成や Git 切り替えでの削除でも、既存の生成 Project を再構成する
    file(GLOB taskSettings CONFIGURE_DEPENDS "${a_root}/AppBuildSettings.cueappsettings")
    if(taskSettings)
        cue_validate_real_path("${taskSettings}")
        if(IS_DIRECTORY "${taskSettings}")
            message(FATAL_ERROR "Cue App build settings must be a file")
        endif()
        file(SIZE "${taskSettings}" taskSize)
        if(taskSize GREATER 4096)
            message(FATAL_ERROR "Cue App build settings exceed 4096 bytes")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${taskSettings}")
        file(READ "${taskSettings}" taskHex HEX)
        cue_validate_project_utf8("${taskHex}")
        file(READ "${taskSettings}" taskText)
        string(REPLACE "\r\n" "\n" taskText "${taskText}")
        # v9 の粒子上限以外は v8 と同じ。旧設定は従来の 3 項目のまま転送する
        if(taskText MATCHES "^formatVersion=([89])\n")
            set(taskResourceVersion "${CMAKE_MATCH_1}")
            if(NOT taskText MATCHES "\nsceneResources=([01]),(0|[1-9][0-9]*),(0|[1-9][0-9]*)(,([1-9][0-9]*))?\n$")
                message(FATAL_ERROR "Missing or invalid Cue App scene resource settings")
            endif()
            set(taskSceneResources "${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3}${CMAKE_MATCH_4}")
            set(taskParticleBudget "${CMAKE_MATCH_5}")
            string(LENGTH "${taskParticleBudget}" taskParticleDigits)
            if((taskResourceVersion EQUAL 8 AND taskParticleDigits) OR
               (taskResourceVersion EQUAL 9 AND NOT taskParticleDigits) OR
               taskParticleDigits GREATER 6 OR taskParticleBudget GREATER 262144)
                message(FATAL_ERROR "Invalid Cue App effect particle budget")
            endif()
            foreach(taskBudget IN ITEMS "${CMAKE_MATCH_2}" "${CMAKE_MATCH_3}")
                string(LENGTH "${taskBudget}" taskBudgetLength)
                if(taskBudgetLength GREATER 5 OR taskBudget GREATER 65536)
                    message(FATAL_ERROR "Cue App scene resource budget out of range")
                endif()
            endforeach()
            string(REGEX REPLACE "\nsceneResources=[0-9,]+\n$" "\n" taskText "${taskText}")
            if(NOT taskText MATCHES "\nstreamingMaxQueued=([1-9][0-9]*)\nstreamingCpuCacheMiB=(0|[1-9][0-9]*)\n$")
                message(FATAL_ERROR "Missing or invalid Cue App streaming budgets")
            endif()
            set(taskMaxQueued "${CMAKE_MATCH_1}")
            set(taskCpuCacheMiB "${CMAKE_MATCH_2}")
            string(LENGTH "${taskMaxQueued}" taskQueuedLength)
            string(LENGTH "${taskCpuCacheMiB}" taskCacheLength)
            if(taskQueuedLength GREATER 4 OR taskMaxQueued GREATER 4096 OR
               taskCacheLength GREATER 5 OR taskCpuCacheMiB GREATER 65536)
                message(FATAL_ERROR "Cue App streaming budgets are out of range")
            endif()
            string(REGEX REPLACE "\nstreamingMaxQueued=[0-9]+\nstreamingCpuCacheMiB=[0-9]+\n$" "\n"
                                 taskText "${taskText}")
        endif()
        # 表示設定の行を分離し、旧形式と同じ 9 個の正規表現キャプチャで他の項目を検証する
        if(taskText MATCHES "^formatVersion=[789]\n")
            if(NOT taskText MATCHES "\ndisplay=([0-9,]+)\n$")
                message(FATAL_ERROR "Missing Cue App display settings")
            endif()
            set(taskDisplay "${CMAKE_MATCH_1}")
            string(REPLACE "," ";" taskFields "${taskDisplay}")
            list(LENGTH taskFields taskCount)
            if(NOT taskCount EQUAL 10)
                message(FATAL_ERROR "Invalid Cue App display field count")
            endif()
            set(taskLimits 16384 16384 10000 2 256 1000 16384 16384 1 1)
            foreach(taskIndex RANGE 0 9)
                list(GET taskFields ${taskIndex} taskField)
                list(GET taskLimits ${taskIndex} taskLimit)
                if(NOT taskField MATCHES "^(0|[1-9][0-9]*)$" OR taskField GREATER taskLimit)
                    message(FATAL_ERROR "Invalid Cue App display value")
                endif()
                set(taskDisplay${taskIndex} "${taskField}")
            endforeach()
            if(NOT taskDisplay0 OR NOT taskDisplay1 OR (taskDisplay5 AND NOT taskDisplay3 EQUAL 2) OR
               (taskDisplay6 AND NOT taskDisplay7) OR (taskDisplay7 AND NOT taskDisplay6) OR
               (taskDisplay9 AND (taskDisplay8 OR taskDisplay3 EQUAL 2)))
                message(FATAL_ERROR "Conflicting Cue App display settings")
            endif()
            string(REGEX REPLACE "\ndisplay=[0-9,]+\n$" "\n" taskText "${taskText}")
        endif()
        set(taskAppSettingsPattern "^formatVersion=([123456789])\nwindowTitle=([^\n]*)\nexecutableName=([^\n]*)\n")
        string(APPEND taskAppSettingsPattern "(streamingGpuTextureMiB=[^\n]*\n)?(lightingMode=[^\n]*\n)?")
        string(APPEND taskAppSettingsPattern "(useScreenEdgeLod=[^\n]*\n)?(useBillboardLod=[^\n]*\n)?(vignette=[^\n]*\n)?")
        string(APPEND taskAppSettingsPattern "(postProcess=[^\n]*\n)?$")
        if(NOT taskText MATCHES "${taskAppSettingsPattern}")
            message(FATAL_ERROR "Cue App build settings format is invalid: ${taskSettings}")
        endif()
        set(taskSettingsVersion "${CMAKE_MATCH_1}")
        set(taskTitleOverride "${CMAKE_MATCH_2}")
        set(taskExeOverride "${CMAKE_MATCH_3}")
        set(taskGpuTextureBudgetLine "${CMAKE_MATCH_4}")
        set(taskLightingLine "${CMAKE_MATCH_5}")
        set(taskScreenEdgeLine "${CMAKE_MATCH_6}")
        set(taskBillboardLine "${CMAKE_MATCH_7}")
        set(taskVignetteLine "${CMAKE_MATCH_8}")
        set(taskPostLine "${CMAKE_MATCH_9}")
        if(NOT taskSettingsVersion STREQUAL "1")
            if(NOT taskGpuTextureBudgetLine MATCHES "^streamingGpuTextureMiB=(0|[1-9][0-9]*)\n$")
                message(FATAL_ERROR "Cue App GPU texture budget must be between 0 and 65536 MiB")
            endif()
            set(taskGpuTextureBudgetOverride "${CMAKE_MATCH_1}")
            string(LENGTH "${taskGpuTextureBudgetOverride}" taskBudgetLength)
            if(taskBudgetLength GREATER 5 OR taskGpuTextureBudgetOverride GREATER 65536)
                message(FATAL_ERROR "Cue App GPU texture budget must be between 0 and 65536 MiB")
            endif()
            set(taskGpuTextureBudgetMiB "${taskGpuTextureBudgetOverride}")
        elseif(NOT taskGpuTextureBudgetLine STREQUAL "")
            message(FATAL_ERROR "Cue App GPU texture budget requires build settings formatVersion 2 or later")
        endif()
        if(taskSettingsVersion GREATER_EQUAL 3)
            if(NOT taskLightingLine MATCHES "^lightingMode=(forward|clustered_forward|deferred)\n$")
                message(FATAL_ERROR "Cue App lighting mode must be forward, clustered_forward, or deferred")
            endif()
            set(taskLightingMode "${CMAKE_MATCH_1}")
        elseif(NOT taskLightingLine STREQUAL "")
            message(FATAL_ERROR "Cue App lighting mode requires build settings formatVersion 3 or later")
        endif()
        if(taskSettingsVersion GREATER_EQUAL 4)
            if(NOT taskScreenEdgeLine MATCHES "^useScreenEdgeLod=(true|false)\n$")
                message(FATAL_ERROR "Cue App screen-edge LOD must be true or false")
            endif()
            set(taskUseScreenEdgeLod "${CMAKE_MATCH_1}")
            if(NOT taskBillboardLine MATCHES "^useBillboardLod=(true|false)\n$")
                message(FATAL_ERROR "Cue App billboard LOD must be true or false")
            endif()
            set(taskUseBillboardLod "${CMAKE_MATCH_1}")
        elseif(NOT taskScreenEdgeLine STREQUAL "" OR NOT taskBillboardLine STREQUAL "")
            message(FATAL_ERROR "Cue App LOD options require build settings formatVersion 4 or later")
        endif()
        if(taskSettingsVersion GREATER_EQUAL 5)
            if(NOT taskVignetteLine MATCHES "^vignette=(true|false)\n$")
                message(FATAL_ERROR "Cue App vignette must be true or false")
            endif()
            set(taskVignette "${CMAKE_MATCH_1}")
        elseif(NOT taskVignetteLine STREQUAL "")
            message(FATAL_ERROR "Cue App vignette requires build settings formatVersion 5 or later")
        endif()
        if(taskSettingsVersion GREATER_EQUAL 6)
            # 設定本文を CMake 式として評価せず、数値だけの一行で製品へ渡す
            if(NOT taskPostLine MATCHES "^postProcess=([1-5],[-0-9eE+.,]+)\n$")
                message(FATAL_ERROR "Invalid Cue App post-process settings")
            endif()
            set(taskPostProcess "${CMAKE_MATCH_1}")
            string(REPLACE "," ";" taskPostValues "${taskPostProcess}")
            list(LENGTH taskPostValues taskPostValueCount)
            list(GET taskPostValues 0 taskPostVersion)
            if((taskPostVersion EQUAL 1 AND NOT taskPostValueCount EQUAL 28) OR
               (taskPostVersion EQUAL 2 AND NOT taskPostValueCount EQUAL 32) OR
               (taskPostVersion EQUAL 3 AND NOT taskPostValueCount EQUAL 37) OR
               (taskPostVersion EQUAL 4 AND NOT taskPostValueCount EQUAL 66) OR
               (taskPostVersion EQUAL 5 AND NOT taskPostValueCount EQUAL 73))
                message(FATAL_ERROR "Invalid Cue App post-process field count")
            endif()
            # 全版共通の露出は構成時にも検出する。全項目の型・値域は配布前に C++ で検証する
            list(GET taskPostValues 1 taskExposure)
            if(NOT taskExposure MATCHES "^-?([0-9]+[.]?[0-9]*|[.][0-9]+)([eE][-+]?[0-9]+)?$" OR
               taskExposure LESS -12 OR taskExposure GREATER 12)
                message(FATAL_ERROR "Invalid Cue App post-process exposure")
            endif()
        elseif(NOT taskPostLine STREQUAL "")
            message(FATAL_ERROR "Cue App post-processing requires build settings formatVersion=6")
        endif()
        foreach(taskValue IN ITEMS "${taskTitleOverride}" "${taskExeOverride}")
            string(HEX "${taskValue}" taskValueHex)
            if(taskValue MATCHES "^ | $" OR taskValueHex MATCHES "^([0-9a-f][0-9a-f])*(0[0-9a-f]|1[0-9a-f]|7f)")
                message(FATAL_ERROR "Cue App build settings contain a control character or edge space")
            endif()
        endforeach()
        string(LENGTH "${taskTitleOverride}" taskTitleSize)
        string(LENGTH "${taskExeOverride}" taskExeSize)
        if(taskTitleSize GREATER 256 OR taskExeSize GREATER 128)
            message(FATAL_ERROR "Cue App build settings exceed the title or executable name limit")
        endif()
        if(NOT taskTitleOverride STREQUAL "")
            set(taskTitle "${taskTitleOverride}")
        endif()
        if(NOT taskExeOverride STREQUAL "")
            foreach(taskForbidden IN ITEMS "<" ">" ":" "\"" "/" "\\" "|" "?" "*" ";" "$" "%" "[" "]")
                string(FIND "${taskExeOverride}" "${taskForbidden}" taskPosition)
                if(NOT taskPosition EQUAL -1)
                    message(FATAL_ERROR "Cue App executable name is invalid: ${taskExeOverride}")
                endif()
            endforeach()
            string(TOLOWER "${taskExeOverride}" taskExeLower)
            if(taskExeLower MATCHES "\\.$|^(con|prn|aux|nul|((com|lpt)([1-9]|¹|²|³))) *($|\\.)")
                message(FATAL_ERROR "Cue App executable name is invalid: ${taskExeOverride}")
            endif()
            set(taskExe "${taskExeOverride}")
        endif()
    endif()
    set("${a_title}" "${taskTitle}" PARENT_SCOPE)
    set("${a_exe}" "${taskExe}" PARENT_SCOPE)
    set("${a_maxQueued}" "${taskMaxQueued}" PARENT_SCOPE)
    set("${a_sceneResources}" "${taskSceneResources}" PARENT_SCOPE)
    set("${a_cpuCacheMiB}" "${taskCpuCacheMiB}" PARENT_SCOPE)
    set("${a_gpuTextureBudgetMiB}" "${taskGpuTextureBudgetMiB}" PARENT_SCOPE)
    set("${a_lightingMode}" "${taskLightingMode}" PARENT_SCOPE)
    set("${a_useScreenEdgeLod}" "${taskUseScreenEdgeLod}" PARENT_SCOPE)
    set("${a_useBillboardLod}" "${taskUseBillboardLod}" PARENT_SCOPE)
    set("${a_vignette}" "${taskVignette}" PARENT_SCOPE)
    set("${a_display}" "${taskDisplay}" PARENT_SCOPE)
    set("${a_postProcess}" "${taskPostProcess}" PARENT_SCOPE)
endfunction()

# 独立アプリとその配布 Target を追加する。Source / Content へは書き込まない
function(cue_add_game_app a_root a_content a_binary a_projectId a_gameTarget a_applicationName a_title
         a_executableName a_startupScene a_gpuTextureBudgetMiB a_lightingMode a_useScreenEdgeLod a_useBillboardLod
         a_vignette a_postProcess a_display a_maxQueued a_cpuCacheMiB a_sceneResources)
    # 実行 File 名には数字始まりも許可し、CMake の予約 Target 名とは区別する
    string(LENGTH "${a_applicationName}" taskNameLength)
    string(TOLOWER "${a_applicationName}" taskNameLower)
    if(taskNameLength GREATER 128 OR NOT a_applicationName MATCHES "^[A-Za-z0-9_-]+$"
       OR taskNameLower MATCHES "^(con|prn|aux|nul|com[1-9]|lpt[1-9])$")
        message(FATAL_ERROR "Cue applicationName is invalid: ${a_applicationName}")
    endif()
    # 一つの Build Tree に一つの App を生成し、利用者の名前は成果物にだけ使用する
    set(taskApplication Cue.GameApp)
    cue_validate_build_path("${a_startupScene}")
    if(IS_ABSOLUTE "${a_startupScene}" OR a_startupScene MATCHES ":" OR NOT a_startupScene MATCHES "\\.cuescene$")
        message(FATAL_ERROR "Cue startupScene must be a relative .cuescene file")
    endif()
    get_filename_component(taskScene "${a_content}/${a_startupScene}" ABSOLUTE)
    cue_path_is_within("${a_content}" "${taskScene}" taskSceneInside)
    if(NOT taskSceneInside OR NOT EXISTS "${taskScene}" OR IS_DIRECTORY "${taskScene}")
        message(FATAL_ERROR "Cue startupScene is missing or outside Content: ${a_startupScene}")
    endif()
    cue_validate_real_path("${taskScene}")
    set(taskRuntime "${a_binary}/App/$<CONFIG>")
    set(taskApp "${_CUE_GAME_OUTPUT}/$<CONFIG>/App")
    foreach(taskConfiguration IN LISTS CMAKE_CONFIGURATION_TYPES)
        cue_validate_generated_directory("${a_binary}/App/${taskConfiguration}")
        cue_validate_generated_directory("${_CUE_GAME_OUTPUT}/${taskConfiguration}/App")
    endforeach()
    cue_add_selected_game_application("${taskApplication}" "${a_gameTarget}.Static" "${taskRuntime}")
    # 表示名に Generator Expression のような文字列があっても、表示用 Data としてそのまま保存する
    set(taskStartupTemplate "${a_binary}/GameStartup.base.cueapp")
    set(taskPackageTemplate "${a_binary}/GamePackage.base.cuepackage")
    set(taskExecutableNameFile "${a_binary}/AppExecutableName.txt")
    # MSBuild が再構成前の Custom Command を保持していても、配布名は生成し直した設定から読む
    file(WRITE "${taskExecutableNameFile}" "${a_executableName}${_CUE_GAME_APPLICATION_SUFFIX}")
    set(taskWidth 1280)
    set(taskHeight 720)
    set(taskFps 60)
    if(NOT a_display STREQUAL "")
        string(REPLACE "," ";" taskDisplayFields "${a_display}")
        list(GET taskDisplayFields 0 taskWidth)
        list(GET taskDisplayFields 1 taskHeight)
        list(GET taskDisplayFields 2 taskFps)
    endif()
    file(WRITE "${taskStartupTemplate}"
        "formatVersion=2\nprojectId=${a_projectId}\ngameTarget=${a_gameTarget}\napplicationName=${a_applicationName}\nplatform=${_CUE_GAME_PLATFORM}\narchitecture=${_CUE_GAME_ARCHITECTURE}\nwindowTitle=${a_title}\nwindowWidth=${taskWidth}\nwindowHeight=${taskHeight}\ntargetFramesPerSecond=${taskFps}\nstreamingGpuTextureMiB=${a_gpuTextureBudgetMiB}\nstreamingMaxQueued=${a_maxQueued}\nstreamingCpuCacheMiB=${a_cpuCacheMiB}\n")
    if(NOT a_sceneResources STREQUAL "")
        file(APPEND "${taskStartupTemplate}" "sceneResources=${a_sceneResources}\n")
    endif()
    if(NOT a_display STREQUAL "")
        file(APPEND "${taskStartupTemplate}" "display=${a_display}\n")
    endif()
    if(NOT a_lightingMode STREQUAL "forward")
        file(APPEND "${taskStartupTemplate}" "lightingMode=${a_lightingMode}\n")
    endif()
    if(a_useScreenEdgeLod OR a_useBillboardLod)
        file(APPEND "${taskStartupTemplate}"
             "useScreenEdgeLod=${a_useScreenEdgeLod}\nuseBillboardLod=${a_useBillboardLod}\n")
    endif()
    if(a_vignette)
        file(APPEND "${taskStartupTemplate}" "vignette=true\n")
    endif()
    if(NOT a_postProcess STREQUAL "")
        file(APPEND "${taskStartupTemplate}" "postProcess=${a_postProcess}\n")
    endif()
    file(WRITE "${taskPackageTemplate}"
        "formatVersion=1\nprojectId=${a_projectId}\ngameTarget=${a_gameTarget}\napplicationName=${a_applicationName}\nplatform=${_CUE_GAME_PLATFORM}\narchitecture=${_CUE_GAME_ARCHITECTURE}\n")
    get_property(taskRuntimeFiles GLOBAL PROPERTY "CUE_GAME_${_CUE_GAME_PLATFORM}_RUNTIME_FILES")
    get_property(taskLicenseFiles GLOBAL PROPERTY "CUE_GAME_${_CUE_GAME_PLATFORM}_LICENSE_FILES")
    get_property(taskDxcDirectory GLOBAL PROPERTY CUE_DXC_RUNTIME_DIR)
    get_property(taskShaderDirectory GLOBAL PROPERTY CUE_SHADER_SOURCE_DIRECTORY)
    if(NOT EXISTS "${taskDxcDirectory}/dxc.exe" OR NOT IS_DIRECTORY "${taskShaderDirectory}")
        message(FATAL_ERROR "Product shader Cook requires the SDK's DXC executable and Shader source directory")
    endif()
    string(REPLACE ";" "\n" taskRuntimeList "${taskRuntimeFiles}")
    string(REPLACE ";" "\n" taskLicenseList "${taskLicenseFiles}")
    # 構成ごとに依存の式を評価し、Release へ開発用 Runtime を混入させない
    file(GENERATE OUTPUT "${a_binary}/AppLists/$<CONFIG>/Runtime.txt" CONTENT "${taskRuntimeList}\n")
    file(GENERATE OUTPUT "${a_binary}/AppLists/$<CONFIG>/Licenses.txt" CONTENT "${taskLicenseList}\n")
    set(taskShaderManifest "${a_binary}/AppLists/$<CONFIG>/CookedShaders.json")
    set(taskAssetCookerTarget)
    if(TARGET CueAssetCooker)
        set(taskAssetCooker "$<TARGET_FILE:CueAssetCooker>")
        set(taskAssetCookerTarget CueAssetCooker)
    else()
        get_filename_component(taskAssetCooker
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../Bin/Tools/CueAssetCooker.exe" ABSOLUTE)
    endif()
    set(taskPackageCommand "${CMAKE_COMMAND}"
        "-DCUE_APP_SOURCE=${taskRuntime}"
        "-DCUE_APP_EXECUTABLE=${taskRuntime}/${a_applicationName}${_CUE_GAME_APPLICATION_SUFFIX}"
        "-DCUE_APP_OUTPUT=${taskApp}"
        "-DCUE_APP_CONFIGURATION=$<CONFIG>"
        "-DCUE_APP_PLATFORM=${_CUE_GAME_PLATFORM}"
        "-DCUE_APP_ARCHITECTURE=${_CUE_GAME_ARCHITECTURE}"
        "-DCUE_APP_PROJECT_ID=${a_projectId}"
        "-DCUE_APP_APPLICATION=${a_applicationName}"
        "-DCUE_APP_EXECUTABLE_NAME_FILE=${taskExecutableNameFile}"
        "-DCUE_STARTUP_TEMPLATE=${taskStartupTemplate}"
        "-DCUE_PACKAGE_TEMPLATE=${taskPackageTemplate}"
        "-DCUE_STARTUP_SCENE=${taskScene}"
        "-DCUE_COOKED_SCENE_ID_FILE=${a_binary}/AppLists/$<CONFIG>/StartupScene.id"
        "-DCUE_APP_CONTENT_ROOT=${a_content}"
        "-DCUE_APP_COOK_CACHE=${a_binary}/Tools"
        "-DCUE_APP_SHADER_MANIFEST=${taskShaderManifest}"
        "-DCUE_APP_DXC_EXECUTABLE=${taskDxcDirectory}/dxc.exe"
        "-DCUE_APP_ASSET_COOKER=${taskAssetCooker}"
        "-DCUE_APP_RUNTIME_LIST=${a_binary}/AppLists/$<CONFIG>/Runtime.txt"
        "-DCUE_APP_LICENSE_LIST=${a_binary}/AppLists/$<CONFIG>/Licenses.txt")
    set(taskPublisher "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PublishGameApp.cmake")
    set(taskInputs "${a_binary}/AppLists/$<CONFIG>/PackageInputs.cpp")
    find_program(taskGamePowerShell NAMES pwsh REQUIRED)
    # Shader Cook の成否を Build が直接受け取り、失敗した場合は Pack を組み立てない
    add_custom_target(${taskApplication}.ShaderCook
        COMMAND "${taskGamePowerShell}" -NoProfile -NonInteractive -File
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/CookGameShaders.ps1" -ShaderRoot "${taskShaderDirectory}"
            -DxcExecutable "${taskDxcDirectory}/dxc.exe" -OutputManifest "${taskShaderManifest}"
            -Configuration "$<CONFIG>"
        BYPRODUCTS "${taskShaderManifest}"
        VERBATIM)
    # F5 でも App の Build だけで公開を完了する。Link に影響しない素材の変更は小さい生成 Source に伝える
    add_custom_target(${taskApplication}.PackageInputs
        COMMAND ${taskPackageCommand} "-DCUE_APP_INPUTS_SOURCE=${taskInputs}" -P "${taskPublisher}"
        BYPRODUCTS "${taskInputs}" "${a_binary}/AppLists/$<CONFIG>/StartupScene.id"
        DEPENDS ${taskApplication}.ProductRuntime ${taskApplication}.ShaderCook ${taskAssetCookerTarget}
        VERBATIM)
    target_sources(${taskApplication} PRIVATE "${taskInputs}")
    add_dependencies(${taskApplication} ${taskApplication}.PackageInputs)
    # Link 済み App の再配布でも POST_BUILD と同じ引数を使えるようにする
    set(taskPublishCommand ${taskPackageCommand} -P "${taskPublisher}")
    set_property(TARGET ${taskApplication} PROPERTY CUE_APP_PUBLISH_COMMAND "${taskPublishCommand}")
    add_custom_command(TARGET ${taskApplication} POST_BUILD COMMAND ${taskPublishCommand} VERBATIM)
    # App が共有 Static を更新した後も、Editor の成果物検証情報を最新に保つ
    add_custom_target(Cue.GameAppPackage DEPENDS ${taskApplication} Cue.GameProjectBuild)
    set_target_properties(${taskApplication} PROPERTIES
        OUTPUT_NAME "${a_applicationName}"
        VS_GLOBAL_DisableFastUpToDateCheck true
        VS_DEBUGGER_COMMAND "${taskApp}/${a_executableName}${_CUE_GAME_APPLICATION_SUFFIX}"
        VS_DEBUGGER_WORKING_DIRECTORY "${taskApp}")
    # 生成した Solution では製品 App を F5 の既定にする
    set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT "${taskApplication}")
    set_property(GLOBAL PROPERTY CUE_CONFIGURED_GAME_APP_TARGET "${taskApplication}")
    set_property(GLOBAL PROPERTY CUE_CONFIGURED_GAME_APP_DIRECTORY "${taskApp}")
    set_property(GLOBAL PROPERTY CUE_CONFIGURED_GAME_APP_EXECUTABLE
        "${taskApp}/${a_executableName}${_CUE_GAME_APPLICATION_SUFFIX}")
endfunction()

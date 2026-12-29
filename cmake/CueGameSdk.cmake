include_guard(GLOBAL)

# ゲームの Root から明示的に選んだ SDK だけを参照し、Engine の開発用 Root は読み込まない
option(CUE_GAME_BUILD_APP "Include the standalone game application and runtime SDK" OFF)

# Source-backed SDK の限定した依存を追加し、ゲームを Configure と IDE の Root に保つ
function(cue_add_standalone_game_project a_file)
    get_filename_component(taskSdkRoot "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
    if(NOT DEFINED CUE_ENGINE_ROOT OR NOT IS_ABSOLUTE "${CUE_ENGINE_ROOT}")
        message(FATAL_ERROR "An explicit absolute CUE_ENGINE_ROOT is required")
    endif()
    get_filename_component(taskRequestedRoot "${CUE_ENGINE_ROOT}" ABSOLUTE)
    string(TOLOWER "${taskSdkRoot}" taskExpectedRoot)
    string(TOLOWER "${taskRequestedRoot}" taskActualRoot)
    if(NOT taskActualRoot STREQUAL taskExpectedRoot OR TARGET Cue.Script)
        message(FATAL_ERROR "The selected CueEngine SDK does not match its CMake entry point or is already loaded")
    endif()
    get_filename_component(taskProject "${a_file}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    get_filename_component(taskProjectRoot "${taskProject}" DIRECTORY)
    string(TOLOWER "${taskProjectRoot}" taskActualProjectRoot)
    string(TOLOWER "${CMAKE_SOURCE_DIR}" taskExpectedProjectRoot)
    if(NOT taskExpectedProjectRoot STREQUAL taskActualProjectRoot AND
       NOT taskExpectedProjectRoot STREQUAL "${taskActualProjectRoot}/assets")
        message(FATAL_ERROR "Open the Cue project directory or its Assets directory")
    endif()

    # 既存 SDK Module の相対参照を依存の生成中だけに閉じ、ゲーム Source の Root は別に保持する
    set(taskGameSourceRoot "${PROJECT_SOURCE_DIR}")
    set(taskGameBinaryRoot "${PROJECT_BINARY_DIR}")
    set(PROJECT_SOURCE_DIR "${taskSdkRoot}")
    # 配布済み SDK はホストの Toolchain に依存せず、同梱されたライブラリで固定する
    set(cueInstalledPackages "${taskSdkRoot}/ThirdParty/vcpkg_installed")
    set(PROJECT_BINARY_DIR "${CMAKE_BINARY_DIR}/EngineSdk")
    include("${taskSdkRoot}/cmake/CueGameProject.cmake")
    cue_validate_real_path("${taskSdkRoot}")
    cue_validate_real_path("${CMAKE_SOURCE_DIR}")
    cue_validate_generated_directory("${PROJECT_BINARY_DIR}")
    cue_select_game_build_target()
    include("${taskSdkRoot}/cmake/CueVersion.cmake")

    if(CUE_GAME_BUILD_APP AND CMAKE_GENERATOR MATCHES "^Visual Studio ")
        # 深い Build Tree でも FileTracker のパス上限に達しないよう、追跡ログをユーザー別の短い場所に置く
        string(TOLOWER "${CMAKE_BINARY_DIR}" taskTrackingWorkspace)
        string(SHA256 taskTrackingId "${taskTrackingWorkspace}")
        string(SUBSTRING "${taskTrackingId}" 0 16 taskTrackingId)
        # Build Tree、Target、構成ごとに分けて MSBuild の増分ビルド用ログを共有しない
        set(taskTrackingRoot "$(LOCALAPPDATA)/CueEngine/BuildTracking/${taskTrackingId}")
        set(taskTrackingDirectory "${taskTrackingRoot}/$(MSBuildProjectName)/$(Configuration)/$(Platform)/")
        list(APPEND CMAKE_VS_GLOBALS
            "TLogLocation=${taskTrackingDirectory}"
            "TLogLocation_ModuleDependencies=${taskTrackingDirectory}ModuleDependencies/"
        )
    endif()

    if(MSVC)
        # Editor が生成する Module と同じ CRT、文字 Code、並列 Compile の条件を使う
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
        add_compile_options(/MP /utf-8)
    endif()
    if(CUE_GAME_BUILD_APP)
        include("${taskSdkRoot}/cmake/CueTracyX.cmake")
        # 事前ビルド済み Target からも各 Module が取得した同じ依存ライブラリを参照する
        set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL TRUE)
    endif()
    include("${taskSdkRoot}/cmake/CueRuntime.cmake")
    cue_add_runtime("${taskSdkRoot}" "${PROJECT_BINARY_DIR}")
    # ゲームの編集用ワークスペースでは、Engine 本体の用途別予算や Profiler を生成しない
    if(NOT CUE_GAME_BUILD_APP)
        set(_CUE_GAME_SDK_SCRIPT_ONLY TRUE)
    endif()
    foreach(taskModule IN ITEMS Foundation Math ScriptData Script)
        add_subdirectory("${taskSdkRoot}/Engine/Source/${taskModule}" "${PROJECT_BINARY_DIR}/${taskModule}")
    endforeach()

    if(CUE_GAME_BUILD_APP)
        # 選択した SDK が同梱する依存を、ゲームの検索 Path より先に使う。
        set(taskGamePackagePrefixes "${CMAKE_PREFIX_PATH}")
        if(CUE_GAME_PLATFORM STREQUAL "Windows" AND CUE_GAME_ARCHITECTURE STREQUAL "x64")
            list(PREPEND CMAKE_PREFIX_PATH "${cueInstalledPackages}/x64-windows")
            if(EXISTS "${taskSdkRoot}/engine.cueengine")
                # 同じゲームの SDK を変更した場合も、旧 SDK の *_DIR キャッシュを優先させない
                foreach(taskPackage IN ITEMS Jolt meshoptimizer Ogg Vorbis recastnavigation)
                    set(${taskPackage}_DIR "${cueInstalledPackages}/x64-windows/share/${taskPackage}")
                endforeach()
            endif()
        endif()
        foreach(taskModule IN ITEMS Assets Audio ECS Platform Project Jobs Navigation Scene RenderData Animation Profiler Logging
                Renderer/RHI Renderer/FrameGraph Renderer/Passes Runtime Physics SceneRuntime ScriptRuntime
                Renderer/SceneRender GameRuntime Renderer/DX12 WindowsHost GameHost/Windows)
            add_subdirectory("${taskSdkRoot}/Engine/Source/${taskModule}" "${PROJECT_BINARY_DIR}/${taskModule}")
        endforeach()
        if(NOT EXISTS "${taskSdkRoot}/engine.cueengine")
            # 配布 SDK では同梱の Asset Cooker、ソースからの Build では Tool Target を使う。
            add_subdirectory("${taskSdkRoot}/Engine/Source/Assets/Tools"
                "${PROJECT_BINARY_DIR}/Assets/Tools" EXCLUDE_FROM_ALL)
        endif()
        set(CMAKE_PREFIX_PATH "${taskGamePackagePrefixes}")
        cue_select_game_libraries("${taskSdkRoot}")
        # 公開前の統合試験がソースへの意図しない切り替えを検出できるようにする
        file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/CueAppLink.txt"
            CONTENT "$<IF:$<TARGET_EXISTS:CuePrebuilt::Cue.GameHost.Windows>,prebuilt,source>\n")
    endif()

    # ゲーム自身の CMake では Source / Binary Root をゲームの値として公開する
    set(PROJECT_SOURCE_DIR "${taskGameSourceRoot}")
    set(PROJECT_BINARY_DIR "${taskGameBinaryRoot}")
    if(CUE_GAME_BUILD_APP)
        cue_add_game_project("${taskProject}")
    else()
        cue_add_game_project("${taskProject}" NO_APP)
    endif()
endfunction()

# Editor からの照会でも製品の Cook と同じ PowerShell と依存解決を使う。
# パスは -D のキャッシュ値やリストに展開せず、個別の引数として渡す。
cmake_minimum_required(VERSION 3.28)
if(NOT CMAKE_ARGC EQUAL 7)
    message(FATAL_ERROR "Expected ContentRoot, StartupScene, AssetCooker and OutputFile")
endif()
find_program(taskPowerShell NAMES pwsh REQUIRED)
get_filename_component(taskCache "${CMAKE_ARGV6}" DIRECTORY)
execute_process(COMMAND "${taskPowerShell}" -NoProfile -NonInteractive -File
    "${CMAKE_CURRENT_LIST_DIR}/CookGameAssets.ps1" -PlanOnly -PackStartupScene
    -ContentRoot "${CMAKE_ARGV3}" -StartupScene "${CMAKE_ARGV4}" -AssetCooker "${CMAKE_ARGV5}"
    -OutputFile "${CMAKE_ARGV6}" -ToolCache "${taskCache}"
    ENCODING UTF-8 COMMAND_ERROR_IS_FATAL ANY)

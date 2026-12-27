cmake_minimum_required(VERSION 3.24)
project(CueRuntimeMigrationTests LANGUAGES CXX)
enable_testing()

# Engine 本体の構成に含めず、生成済みの Debug SDK と照合する
get_filename_component(engine "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(engineBuild "${engine}/out/build/windows-vs2026" CACHE PATH "CueEngine の既存ビルド先")
set(dungeonSources "" CACHE PATH "比較用に復元した Dungeon の Assets/Source")
set(compiler "${engine}/Engine/Source/CueRuntime/Compiler")
set(game "${CMAKE_CURRENT_SOURCE_DIR}/../Examples/Dungeon")
find_program(powershell NAMES pwsh REQUIRED)

function(convert_script name typeId directory)
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp"
        COMMAND "${powershell}" -NoProfile -NonInteractive -File "${compiler}/Compile.ps1"
            -Source "${directory}/${name}.cs" -Output "${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp"
            -TypeId "${typeId}" -Registration "${name}"
        DEPENDS "${directory}/${name}.cs" "${compiler}/Compile.ps1" "${compiler}/Compiler.cs"
                "${compiler}/Contract.cs"
        VERBATIM)
endfunction()

function(add_native_test target)
    add_executable(${target} ${ARGN})
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_options(${target} PRIVATE /utf-8 /W4)
    foreach(module IN ITEMS Script ScriptData Math Foundation CueRuntime)
        target_include_directories(${target} PRIVATE "${engine}/Engine/Source/${module}/Public")
    endforeach()
    foreach(module IN ITEMS Script ScriptData)
        target_link_libraries(${target} PRIVATE "${engineBuild}/Engine/Source/${module}/$<CONFIG>/Cue.${module}.lib")
    endforeach()
    add_test(NAME ${target} COMMAND ${target})
endfunction()

convert_script(Callback test.CueRuntime "${compiler}/Tests")
convert_script(References test.References "${compiler}/Tests")
convert_script(Counter test.Counter "${CMAKE_CURRENT_SOURCE_DIR}")
convert_script(DungeonCamera game.DungeonCamera "${game}")
convert_script(PlayerMovement game.PlayerMovement "${game}")
convert_script(PickupTrigger game.PickupTrigger "${game}")
add_native_test(Callback CallbackTests.cpp Callback.cpp)
add_native_test(References ReferenceTests.cpp References.cpp)
target_include_directories(References PRIVATE "${engine}/Engine/Source/CueRuntime/Memory/Public")
target_link_libraries(References PRIVATE "${engineBuild}/Engine/Source/CueRuntime/Memory/$<CONFIG>/Cue.Memory.lib")
add_native_test(NativeBase NativeTests.cpp Counter.cpp)
target_include_directories(NativeBase PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_native_test(Ported DungeonScripts.cpp DungeonCamera.cpp PlayerMovement.cpp PickupTrigger.cpp)
if(dungeonSources)
    add_native_test(Reference DungeonScripts.cpp "${dungeonSources}/DungeonCamera.cpp"
                    "${dungeonSources}/PlayerMovement.cpp" "${dungeonSources}/PickupTrigger.cpp")
endif()

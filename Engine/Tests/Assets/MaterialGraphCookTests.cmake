# 値だけ異なる v7 の二つの材質を収録し、共通の式を一度だけ DXC へ渡す
cmake_minimum_required(VERSION 3.25)
set(content "${CUE_FIXTURE_ROOT}/Content")
set(pack "${CUE_FIXTURE_ROOT}/Product/Assets.cuepak")
file(MAKE_DIRECTORY "${content}")
execute_process(COMMAND "${CUE_GRAPH_TEST}" "Example.hlsl" "Instance.cuemat" "Base.cuemat"
    WORKING_DIRECTORY "${content}" COMMAND_ERROR_IS_FATAL ANY)
set(scene "${content}/Boot.cuescene")
file(WRITE "${scene}" "formatVersion=16\nsceneId=00000000-1111-4000-8000-000000000001\nname=Startup\n")
set(index 1)
foreach(id IN ITEMS d35cc395-7476-480e-9f8b-914fecebf70f 7248a69e-ced0-4d74-9195-ee0ded44ec95)
    math(EXPR index "${index}+1")
    file(APPEND "${scene}" "\n[object 00000000-1111-4000-8000-00000000000${index}]\nname=Cube${index}\n"
        "transform.position=${index},0,0\ntransform.rotation=0,0,0,1\ntransform.scale=1,1,1\n"
        "mesh.assetId=cue://engine/mesh/cube\nmaterial.assetId=${id}\n")
endforeach()
set(command pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
    -ContentRoot "${content}" -OutputFile "${pack}" -StartupScene "${scene}" -ToolCache "${CUE_FIXTURE_ROOT}/Tools"
    -AssetCooker "${CUE_ASSET_COOKER}" -PackStartupScene)
execute_process(COMMAND ${command} -DxcExecutable "${CUE_DXC}" COMMAND_ERROR_IS_FATAL ANY)
file(GLOB shaders "${CUE_FIXTURE_ROOT}/Product/MaterialShaders/*.dxil")
list(LENGTH shaders count)
if(NOT count EQUAL 1)
    message(FATAL_ERROR "Expected a single compiled material graph")
endif()
file(READ "${shaders}" magic LIMIT 4 HEX)
if(NOT magic STREQUAL "44584243")
    message(FATAL_ERROR "Expected a DXIL container")
endif()

# DXC 不在を黙認して壊れた Pack で置換しない
file(SHA256 "${pack}" before)
execute_process(COMMAND ${command} -DxcExecutable "${CUE_FIXTURE_ROOT}/missing.exe"
    RESULT_VARIABLE status ERROR_VARIABLE error)
file(SHA256 "${pack}" after)
if(status EQUAL 0 OR NOT error MATCHES "Material graph Cook requires" OR NOT before STREQUAL after)
    message(FATAL_ERROR "Failed Cook did not preserve the previous Pack: ${error}")
endif()

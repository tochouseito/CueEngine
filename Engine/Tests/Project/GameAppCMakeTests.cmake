cmake_minimum_required(VERSION 4.2)

# Engine の通常 Build と競合しない小さい Host Fixture で、静的 Link と配布処理だけを検証する
foreach(taskKey IN ITEMS CUE_SOURCE_ROOT CUE_FIXTURE_ROOT CUE_GENERATOR CUE_CONFIGURATION CUE_DXC_RUNTIME_DIR CUE_ASSET_COOKER)
    if(NOT DEFINED ${taskKey} OR "${${taskKey}}" STREQUAL "")
        message(FATAL_ERROR "Game App CMake test argument is missing: ${taskKey}")
    endif()
endforeach()
string(RANDOM LENGTH 20 ALPHABET 0123456789abcdef taskNonce)
set(taskRoot "${CUE_FIXTURE_ROOT}/${taskNonce}")
set(taskEngine "${taskRoot}/Engine")
set(taskGame "${taskRoot}/日本語 App")
set(taskBuild "${taskRoot}/BuildTree")
set(taskProject "${taskGame}/Game.cueproj")
file(MAKE_DIRECTORY "${taskEngine}" "${taskGame}/Source" "${taskGame}/Content/Scenes")
set(taskBootstrap [=[
cmake_minimum_required(VERSION 4.2)
project(CueGameAppFixture LANGUAGES CXX)
add_library(Cue.Script INTERFACE)
add_library(Cue.Memory INTERFACE)
add_library(CueRuntime.Foundation INTERFACE)
target_include_directories(Cue.Script INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
add_library(Cue.GameHost.Windows INTERFACE)
add_executable(CueAssetCooker IMPORTED GLOBAL)
set_target_properties(CueAssetCooker PROPERTIES IMPORTED_LOCATION "@CUE_ASSET_COOKER@")
add_library(Cue.WinPixEventRuntime SHARED IMPORTED GLOBAL)
set_target_properties(Cue.WinPixEventRuntime PROPERTIES IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/FixturePix.dll")
foreach(taskAudioTarget IN ITEMS Ogg::ogg Vorbis::vorbis Vorbis::vorbisfile)
    string(REGEX REPLACE "^.*::" "" taskAudioName "${taskAudioTarget}")
    add_library(${taskAudioTarget} SHARED IMPORTED GLOBAL)
    set_target_properties(${taskAudioTarget} PROPERTIES
        IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/${taskAudioName}.dll")
endforeach()
set_property(GLOBAL PROPERTY CUE_DXC_RUNTIME_DIR "@CUE_DXC_RUNTIME_DIR@")
set_property(GLOBAL PROPERTY CUE_SHADER_SOURCE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/Shader")
include("@CUE_SOURCE_ROOT@/cmake/CueGameProject.cmake")
set_property(GLOBAL PROPERTY CUE_GAME_Windows_MAIN_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/Main.cpp")
cue_add_game_project("${CUE_GAME_PROJECT}")
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/Stage/$<CONFIG>.txt" CONTENT "$<TARGET_FILE:Cue.GameApp>")
]=])
string(CONFIGURE "${taskBootstrap}" taskBootstrap @ONLY)
file(WRITE "${taskEngine}/CMakeLists.txt" "${taskBootstrap}")
file(WRITE "${taskEngine}/Main.cpp" "#include <windows.h>\nextern \"C\" int game_value();\nint WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int) { return game_value() == 42 ? 0 : 1; }\n")
file(WRITE "${taskEngine}/FixturePix.dll" "Fixture runtime\n")
foreach(taskAudioFile IN ITEMS ogg.dll vorbis.dll vorbisfile.dll)
    file(WRITE "${taskEngine}/${taskAudioFile}" "Fixture audio runtime\n")
endforeach()
file(COPY "${CUE_SOURCE_ROOT}/Engine/Shader" DESTINATION "${taskEngine}")
set(taskShader "${taskEngine}/Shader/Hlsl/StaticMesh.hlsl")
set(taskInclude "${taskEngine}/Shader/Hlsl/FixtureColor.hlsli")
file(WRITE "${taskInclude}" "#define CUE_FIXTURE_SCALE 0.9\n")
file(READ "${taskShader}" taskOriginalShader)
string(REPLACE "encode_srgb(color.rgb)" "encode_srgb(color.rgb * CUE_FIXTURE_SCALE)"
    taskFixtureShader "${taskOriginalShader}")
if(taskOriginalShader STREQUAL taskFixtureShader)
    message(FATAL_ERROR "StaticMesh fixture cannot apply its Include to the Pixel Shader")
endif()
file(WRITE "${taskShader}" "#include \"FixtureColor.hlsli\"\n${taskFixtureShader}")
# 空の登録表から通常の入口を生成し、リンク確認用の関数だけを両方の対象へ追加する
file(WRITE "${taskEngine}/Script/ModuleEntry.h" "#define CUE_DEFINE_SCRIPT_MODULE(...)\n")
file(WRITE "${taskGame}/Source/ScriptSources.cueide" "formatVersion=2\n")
file(WRITE "${taskGame}/Source/CMakeLists.txt" [=[
cue_add_game_scripts(OtherGame)
target_sources(OtherGame PRIVATE Game.cpp)
target_sources(OtherGame.Static PRIVATE Game.cpp)
]=])
file(WRITE "${taskGame}/Source/Game.cpp" "extern \"C\" __declspec(dllexport) int game_value() { return 42; }\n")
set(taskScene "${taskGame}/Content/Scenes/Start.cuescene")
set(taskSceneId "f949fddd-d27b-4fd4-9ebe-48a220f7ff40")
set(taskMaterialId "5fef8aed-48d1-46a0-8972-c3fcb1839300")
set(taskModelId "f149fddd-d27b-4fd4-9ebe-48a220f7ff40")
set(taskSceneHeader "formatVersion=22\nsceneId=${taskSceneId}\n")
set(taskTransform "transform.position=0,0,0\ntransform.rotation=0,0,0,1\ntransform.scale=1,1,1\n")
string(CONCAT taskSceneAssets
    "\n[object 48e92f4c-8307-43b5-b44d-bd4e10c083c1]\n"
    "name=Triangle\n${taskTransform}mesh.assetId=${taskModelId}\nmesh.locomotion=0,0,0,0.1,3,0.2\n"
    "\n[object 029ea986-5b11-458f-9d9d-e729bd259777]\n"
    "name=Cube\n${taskTransform}mesh.assetId=cue://engine/mesh/cube\n"
    "collider.shape=box\ncollider.halfExtents=0.5,0.5,0.5\ncollider.offset=0,0,0\n"
    "collider.radius=0.5\ncollider.halfHeight=0.5\ncollider.isTrigger=false\ncollider.layer=8\n")
string(ASCII 239 187 191 taskSceneBom)
file(WRITE "${taskScene}" "${taskSceneBom}${taskSceneHeader}name=Fixture scene original\n${taskSceneAssets}")
set(taskInputFile "${taskGame}/Content/InputSettings.cueinput")
file(WRITE "${taskInputFile}" "formatVersion=1\nSpace=Space,1,0\n")
set(taskModel "${taskGame}/Content/Models/Triangle.cuemodel")
file(MAKE_DIRECTORY "${taskGame}/Content/Models")
# 頂点属性と UUID の Layout が Cook の索引にそのまま渡るよう最小の三角形を作る
file(WRITE "${taskRoot}/WriteModel.ps1" [=[
param([string]$Path, [string]$ModelId, [string]$MaterialId)
$writer = [IO.BinaryWriter]::new([IO.File]::Create($Path))
try {
    $writer.Write([Text.Encoding]::ASCII.GetBytes('CUEMODL1' + $ModelId + $MaterialId))
    foreach ($value in 3, 3, 0, 2) { $writer.Write([uint32]$value) }
    foreach ($value in 0, 0, 0, 1, 0, 0, 0, 1, 0) { $writer.Write([float]$value) }
    foreach ($value in 0, 1, 2) { $writer.Write([uint16]$value) }
} finally { $writer.Dispose() }
]=])
find_program(taskPowerShell NAMES pwsh REQUIRED)
execute_process(COMMAND "${taskPowerShell}" -NoProfile -NonInteractive -File "${taskRoot}/WriteModel.ps1"
    -Path "${taskModel}" -ModelId "${taskModelId}" -MaterialId "${taskMaterialId}" COMMAND_ERROR_IS_FATAL ANY)
set(taskMaterial "${taskGame}/Content/Materials/Tint.cuemat")
set(taskMaterialBase "version=1\nassetId=${taskMaterialId}\ntype=Material\nbaseColor=")
file(WRITE "${taskMaterial}" "${taskMaterialBase}0.8,0.1,0.2,1\n")
file(WRITE "${taskGame}/Content/Materials/Unused.cuemat"
    "version=1\nassetId=83976976-4819-4af3-aab4-670bf3bf1255\ntype=Material\nbaseColor=1,1,1,1\n")
set(taskDescriptor "formatVersion=1\nprojectId=8f533c49-d416-47ea-98c1-026822b1e6ed\nname=日本語 App; $<literal title>\napplicationName=123Game\nscriptMode=cue-runtime\nsourceRoot=Source\ncontentRoot=Content\nstartupScene=Scenes/Start.cuescene\ngameTarget=OtherGame\n")
file(WRITE "${taskProject}" "${taskDescriptor}")
file(SHA256 "${taskScene}" taskSourceHash)
set(taskConfigure "${CMAKE_COMMAND}" -S "${taskEngine}" -B "${taskBuild}" -G "${CUE_GENERATOR}"
    "-DCMAKE_CONFIGURATION_TYPES=Debug;Development;Release" "-DCMAKE_BUILD_TYPE=${CUE_CONFIGURATION}"
    "-DCUE_GAME_PLATFORM=Windows" "-DCUE_GAME_ARCHITECTURE=x64" "-DCUE_GAME_PROJECT=${taskProject}")
if(DEFINED CUE_GENERATOR_PLATFORM AND NOT CUE_GENERATOR_PLATFORM STREQUAL "")
    list(APPEND taskConfigure -A "${CUE_GENERATOR_PLATFORM}")
endif()
string(REPLACE "Debug;Development;Release" "Debug\\;Development\\;Release" taskConfigure "${taskConfigure}")
execute_process(COMMAND ${taskConfigure} RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
if(NOT taskResult EQUAL 0)
    message(FATAL_ERROR "Game App configure failed: ${taskOutput}\n${taskError}")
endif()
set(taskApp "${taskGame}/Build/Windows/x64/${CUE_CONFIGURATION}/App")
file(READ "${taskBuild}/Stage/${CUE_CONFIGURATION}.txt" taskStagedExecutable)
get_filename_component(taskStagedApp "${taskStagedExecutable}" DIRECTORY)
get_filename_component(taskStageRoot "${taskStagedApp}/../.." ABSOLUTE)
set(taskShaderManifest "${taskStageRoot}/AppLists/${CUE_CONFIGURATION}/CookedShaders.json")
# 改名前の配布先を利用者の既存成果物として残し、新しい App の Build で触れない
set(taskLegacyOutput "${taskGame}/Build/Windows/x64/${CUE_CONFIGURATION}/Player")
file(MAKE_DIRECTORY "${taskLegacyOutput}")
file(WRITE "${taskLegacyOutput}/UserNote.txt" "Previous output must remain\n")
if(EXISTS "${taskApp}/GamePackage.cuepackage")
    message(FATAL_ERROR "Configure incorrectly published a completed App")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}" --target Cue.GameApp
    RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
if(NOT taskResult EQUAL 0)
    message(FATAL_ERROR "Game App static build failed: ${taskOutput}\n${taskError}")
endif()
foreach(taskFile IN ITEMS 123Game.exe GameStartup.cueapp GamePackage.cuepackage Content/Assets.cuepak InputSettings.cueinput)
    if(NOT EXISTS "${taskApp}/${taskFile}")
        message(FATAL_ERROR "Game App package file is missing: ${taskFile}")
    endif()
endforeach()
if(EXISTS "${taskApp}/Content/Materials/Tint.cuemat" OR EXISTS "${taskApp}/Content/Models/Triangle.cuemodel")
    message(FATAL_ERROR "An authored Material or Model leaked outside the cooked pack")
endif()
if(EXISTS "${taskApp}/Content/Scenes/Start.cuescene" OR EXISTS "${taskStagedApp}/Content/Scenes/Start.cuescene")
    message(FATAL_ERROR "The bundled startup Scene leaked as an authored file")
endif()
foreach(taskDirectory IN ITEMS "${taskApp}" "${taskStagedApp}")
    file(GLOB_RECURSE taskLooseShaders "${taskDirectory}/*.hlsl" "${taskDirectory}/*.hlsli"
        "${taskDirectory}/*.dxil" "${taskDirectory}/dxcompiler.dll" "${taskDirectory}/dxil.dll")
    if(taskLooseShaders)
        message(FATAL_ERROR "Shader input or individually staged DXIL leaked into App: ${taskLooseShaders}")
    endif()
endforeach()
file(READ "${taskApp}/Content/Assets.cuepak" taskAssetCount OFFSET 8 LIMIT 4 HEX)
file(READ "${taskApp}/Content/Assets.cuepak" taskPackVersion LIMIT 8 HEX)
file(READ "${taskApp}/Content/Assets.cuepak" taskDependencyCount OFFSET 12 LIMIT 4 HEX)
file(READ "${CUE_SOURCE_ROOT}/cmake/GameShaderVariants.json" taskShaderVariants)
string(JSON taskExpectedShaders LENGTH "${taskShaderVariants}")
math(EXPR taskExpectedAssets "3 + ${taskExpectedShaders}")
string(REGEX REPLACE "^(..)(..)(..)(..)$" "\\4\\3\\2\\1" taskAssetCount "${taskAssetCount}")
math(EXPR taskAssetCount "0x${taskAssetCount}")
if(NOT taskPackVersion STREQUAL "4355455041434b34" OR NOT taskAssetCount EQUAL taskExpectedAssets
    OR NOT taskDependencyCount STREQUAL "02000000")
    message(FATAL_ERROR "The product pack must index Scene, Model, Material and all declared Shader variants")
endif()
file(READ "${taskShaderManifest}" taskPreviousShaders)
string(JSON taskShaderCount LENGTH "${taskPreviousShaders}")
if(NOT taskShaderCount EQUAL taskExpectedShaders)
    message(FATAL_ERROR "Product Shader Cook did not produce all declared variants")
endif()
math(EXPR taskLastShaderIndex "${taskShaderCount} - 1")
set(taskShaderKeys)
set(taskShaderConsumers)
set(taskIncludeConsumers)
foreach(taskIndex RANGE 0 ${taskLastShaderIndex})
    string(JSON taskKey GET "${taskPreviousShaders}" "${taskIndex}" key)
    list(APPEND taskShaderKeys "${taskKey}")
    # 本体の変更はソースのハッシュにも反映されるため、条件コンパイルにかかわらず再 Cook する
    if(taskKey MATCHES "^Hlsl/StaticMesh\\.hlsl\\|")
        list(APPEND taskShaderConsumers "${taskKey}")
    endif()
    # Include の変更はプリプロセス後に残る場合だけ伝播する
    # WARP の材質診断では Fixture の倍率を掛ける照明結果の出力が除外される
    if(taskKey MATCHES "^Hlsl/(StaticMesh|MeshShaderForward|ModernVisibility)\\.hlsl\\|"
       AND NOT taskKey MATCHES "\\|CUE_WARP_MATERIAL_VIEW=")
        list(APPEND taskIncludeConsumers "${taskKey}")
    endif()
endforeach()
if(NOT "Hlsl/StaticMesh.hlsl|ps_main|ps_6_0|" IN_LIST taskShaderKeys
   OR NOT "Hlsl/StaticMesh.hlsl|ps_main|ps_6_0|CUE_SCENE_TEXTURE_COUNT=256" IN_LIST taskShaderKeys
   OR NOT "Hlsl/StaticMesh.hlsl|ps_main|ps_6_0|CUE_SCENE_MOTION=1" IN_LIST taskShaderKeys
   OR NOT "Hlsl/StaticMesh.hlsl|ps_gbuffer|ps_6_0|CUE_SCENE_TEXTURE_COUNT=256|CUE_SCENE_MOTION=1" IN_LIST taskShaderKeys
   OR NOT "Hlsl/ModernVisibility.hlsl|ps_resolve|ps_6_6|CUE_SCENE_MOTION=1" IN_LIST taskShaderKeys
   OR NOT "Hlsl/StaticMesh.hlsl|ps_deferred|ps_6_0|CUE_DEFERRED_LIGHTING=1" IN_LIST taskShaderKeys)
    message(FATAL_ERROR "Product Shader Cook must include both MeshPass variants and Deferred shadow sampling")
endif()
# 本体を Include する Shader でも倍率の式が変わる
list(APPEND taskShaderConsumers ${taskIncludeConsumers})
list(REMOVE_DUPLICATES taskShaderConsumers)
file(SHA256 "${taskApp}/Content/Assets.cuepak" taskOldPack)
foreach(taskFile IN ITEMS ogg.dll vorbis.dll vorbisfile.dll LibOgg-BSD-3-Clause.txt LibVorbis-BSD-3-Clause.txt)
    if(NOT EXISTS "${taskApp}/${taskFile}")
        message(FATAL_ERROR "App is missing an audio runtime dependency or license: ${taskFile}")
    endif()
endforeach()
foreach(taskFile IN ITEMS WinPixEventRuntime.dll WinPixEventRuntime-MIT.txt WinPixEventRuntime-ThirdPartyNotices.txt)
    if(CUE_CONFIGURATION STREQUAL "Release")
        if(EXISTS "${taskApp}/${taskFile}")
            message(FATAL_ERROR "Release App unexpectedly contains PIX: ${taskFile}")
        endif()
    elseif(NOT EXISTS "${taskApp}/${taskFile}")
        message(FATAL_ERROR "Development App is missing PIX: ${taskFile}")
    endif()
endforeach()
file(GLOB_RECURSE taskDebugFiles "${taskApp}/*.pdb" "${taskApp}/*.lib" "${taskApp}/*.exp")
if(taskDebugFiles)
    message(FATAL_ERROR "App contains build-only artifacts: ${taskDebugFiles}")
endif()
if(EXISTS "${taskApp}/OtherGame.dll" OR EXISTS "${taskGame}/Build/Windows/x64/${CUE_CONFIGURATION}/Runtime/OtherGame.dll")
    message(FATAL_ERROR "Building the static App unexpectedly built or packaged the game DLL")
endif()
file(READ "${taskApp}/GameStartup.cueapp" taskStartup)
string(FIND "${taskStartup}" "windowTitle=日本語 App; $<literal title>\n" taskTitle)
if(taskTitle LESS 0 OR NOT taskStartup MATCHES "configuration=${CUE_CONFIGURATION}"
   OR NOT taskStartup MATCHES "applicationName=123Game\n" OR NOT taskStartup MATCHES "formatVersion=2\n"
   OR NOT taskStartup MATCHES "startupSceneAssetId=${taskSceneId}\n" OR taskStartup MATCHES "startupScene=")
    message(FATAL_ERROR "Game App startup settings lost the literal title, configuration or application name")
endif()
file(SHA256 "${taskScene}" taskAfterHash)
if(NOT taskAfterHash STREQUAL taskSourceHash)
    message(FATAL_ERROR "Game App publication changed the original scene")
endif()
# F5 と同じ exe Target から、Code を変更せずに Cook 入力だけを更新する
foreach(taskKind IN ITEMS Scene Shader Include Material)
    if(taskKind STREQUAL "Material")
        file(WRITE "${taskMaterial}" "${taskMaterialBase}0.2,0.1,0.8,1\n")
    elseif(taskKind STREQUAL "Scene")
        # Scene の ID と Pack を同じ再 Build で切り替える
        set(taskSceneId "f949fddd-d27b-4fd4-9ebe-48a220f7ff41")
        set(taskSceneHeader "formatVersion=22\nsceneId=${taskSceneId}\n")
        file(WRITE "${taskScene}" "${taskSceneHeader}name=Scene only change\n${taskSceneAssets}")
    elseif(taskKind STREQUAL "Shader")
        string(REPLACE "* CUE_FIXTURE_SCALE" "* (CUE_FIXTURE_SCALE * 0.8)" taskChangedShader "${taskFixtureShader}")
        file(WRITE "${taskShader}" "#include \"FixtureColor.hlsli\"\n${taskChangedShader}")
    else()
        file(WRITE "${taskInclude}" "#define CUE_FIXTURE_SCALE 0.6\n")
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
        --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
    string(REGEX MATCHALL "Cue App package:" taskPublications "${taskOutput}")
    list(LENGTH taskPublications taskCount)
    if(NOT taskResult EQUAL 0 OR NOT taskCount EQUAL 1)
        message(FATAL_ERROR "Expected one publication after ${taskKind} update: ${taskOutput}\n${taskError}")
    endif()
    file(SHA256 "${taskApp}/Content/Assets.cuepak" taskNewPack)
    file(SHA256 "${taskStagedApp}/Content/Assets.cuepak" taskStagedPack)
    if(taskNewPack STREQUAL taskOldPack OR NOT taskNewPack STREQUAL taskStagedPack)
        message(FATAL_ERROR "Game App publication did not rebuild the pack after ${taskKind} changed")
    endif()
    set(taskOldPack "${taskNewPack}")
    if(taskKind STREQUAL "Scene")
        file(READ "${taskApp}/GameStartup.cueapp" taskUpdatedStartup)
        if(NOT taskUpdatedStartup MATCHES "startupSceneAssetId=${taskSceneId}\n")
            message(FATAL_ERROR "Game App publication kept the previous startup Scene ID")
        endif()
    elseif(taskKind STREQUAL "Shader" OR taskKind STREQUAL "Include")
        set(taskAffectedKeys "${task${taskKind}Consumers}")
        list(LENGTH taskAffectedKeys taskAffectedVariants)
        math(EXPR taskExpectedReused "${taskExpectedShaders} - ${taskAffectedVariants}")
        if(NOT taskOutput MATCHES "Shader Cook: ${taskAffectedVariants} compiled, ${taskExpectedReused} reused")
            message(FATAL_ERROR "Expected ${taskAffectedVariants} compiled, ${taskExpectedReused} reused after ${taskKind} update: ${taskOutput}")
        endif()
        file(READ "${taskShaderManifest}" taskUpdatedShaders)
        string(JSON taskUpdatedCount LENGTH "${taskUpdatedShaders}")
        if(NOT taskUpdatedCount EQUAL taskShaderCount)
            message(FATAL_ERROR "Shader Cook changed variant count")
        endif()
        foreach(taskIndex RANGE 0 ${taskLastShaderIndex})
            string(JSON taskKey GET "${taskUpdatedShaders}" "${taskIndex}" key)
            string(JSON taskBeforePath GET "${taskPreviousShaders}" "${taskIndex}" path)
            string(JSON taskAfterPath GET "${taskUpdatedShaders}" "${taskIndex}" path)
            if(NOT taskKey IN_LIST taskAffectedKeys AND NOT taskBeforePath STREQUAL taskAfterPath)
                message(FATAL_ERROR "Unrelated Shader variant ${taskKey} was replaced after ${taskKind} update")
            endif()
        endforeach()
        set(taskPreviousShaders "${taskUpdatedShaders}")
    endif()
endforeach()
foreach(taskFile IN ITEMS GameStartup.cueapp GamePackage.cuepackage InputSettings.cueinput)
    file(READ "${taskApp}/${taskFile}" taskPublishedText)
    file(READ "${taskStagedApp}/${taskFile}" taskStagedText)
    if(NOT taskStagedText STREQUAL taskPublishedText)
        message(FATAL_ERROR "The build-tree debug executable has different startup metadata: ${taskFile}")
    endif()
endforeach()
file(WRITE "${taskInputFile}" "formatVersion=1\nSpace=Enter,1,0\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(READ "${taskApp}/InputSettings.cueinput" taskPackagedInput)
file(READ "${taskStagedApp}/InputSettings.cueinput" taskDebugInput)
file(SHA256 "${taskApp}/Content/Assets.cuepak" taskPreservedPack)
if(NOT taskResult EQUAL 0 OR NOT taskPackagedInput STREQUAL "formatVersion=1\nSpace=Enter,1,0\n"
   OR NOT taskDebugInput STREQUAL taskPackagedInput OR NOT taskPreservedPack STREQUAL taskOldPack)
    message(FATAL_ERROR "InputManager settings change did not publish independently: ${taskOutput}\n${taskError}")
endif()
# Runtime が読めない設定で、前回正常に起動できた製品と F5 の設定を上書きしない
file(WRITE "${taskInputFile}" "formatVersion=2\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(READ "${taskApp}/InputSettings.cueinput" taskAfterInvalidInput)
file(READ "${taskStagedApp}/InputSettings.cueinput" taskAfterInvalidDebugInput)
file(SHA256 "${taskApp}/Content/Assets.cuepak" taskPreservedPack)
if(taskResult EQUAL 0 OR NOT "${taskOutput}${taskError}" MATCHES "InputSettings.formatVersion"
   OR NOT taskAfterInvalidInput STREQUAL taskPackagedInput OR NOT taskAfterInvalidDebugInput STREQUAL taskDebugInput
   OR NOT taskPreservedPack STREQUAL taskOldPack)
    message(FATAL_ERROR "Invalid InputManager settings were not rejected safely: ${taskOutput}\n${taskError}")
endif()
file(REMOVE "${taskInputFile}")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
if(NOT taskResult EQUAL 0 OR EXISTS "${taskApp}/InputSettings.cueinput"
   OR EXISTS "${taskStagedApp}/InputSettings.cueinput")
    message(FATAL_ERROR "Removing project InputManager settings left old settings in the App: ${taskOutput}\n${taskError}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
if(NOT taskResult EQUAL 0 OR taskOutput MATCHES "Cue App package:"
   OR NOT taskOutput MATCHES "Shader Cook: 0 compiled, ${taskExpectedShaders} reused")
    message(FATAL_ERROR "Unchanged App inputs caused another publication: ${taskOutput}\n${taskError}")
endif()
# Shader Cook で失敗しても、その前に完成した App と Pack を維持する
file(READ "${taskInclude}" taskValidInclude)
file(APPEND "${taskInclude}" "\n#error Simulated shader cook failure\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError TIMEOUT 25)
file(SHA256 "${taskApp}/Content/Assets.cuepak" taskPreservedPack)
if(NOT taskResult MATCHES "^[1-9][0-9]*$" OR NOT EXISTS "${taskApp}/GamePackage.cuepackage"
   OR NOT taskPreservedPack STREQUAL taskOldPack
   OR NOT "${taskOutput}${taskError}" MATCHES "StaticMesh\\.hlsl\\|vs_main\\|vs_6_0")
    message(FATAL_ERROR "Failed Shader Cook removed the last complete App: ${taskOutput}\n${taskError}")
endif()
file(WRITE "${taskInclude}" "${taskValidInclude}")
# 既存 Editor 成果物の Manifest を用意し、App の再 Build が Static を更新する状況を作る
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameProjectBuild RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
if(NOT taskResult EQUAL 0)
    message(FATAL_ERROR "Game module fixture build failed: ${taskOutput}\n${taskError}")
endif()
set(taskArtifacts "${taskGame}/Build/Windows/x64/${CUE_CONFIGURATION}")
file(SHA256 "${taskArtifacts}/Libraries/OtherGameStatic.lib" taskPreviousStaticHash)
# 返り値は維持し、最適化されない観測可能な変数で Object の変化を保証する
file(WRITE "${taskGame}/Source/Game.cpp"
    "extern \"C\" __declspec(dllexport) int game_value() { volatile int value = 41; return value + 1; }\n")
# Scene だけの変更も専用 Package Target で回収する
file(WRITE "${taskScene}" "${taskSceneHeader}name=Fixture scene changed\n${taskSceneAssets}")
file(MAKE_DIRECTORY "${taskApp}/Content/Scenes" "${taskStagedApp}/Content/Scenes")
file(WRITE "${taskApp}/Content/Scenes/Start.cuescene" "Old owned loose Scene\n")
file(WRITE "${taskStagedApp}/Content/Scenes/Start.cuescene" "Old staged loose Scene\n")
file(APPEND "${taskApp}/.cue-app-files" "Content/Scenes/Start.cuescene\n")
foreach(taskDirectory IN ITEMS "${taskApp}" "${taskStagedApp}")
    file(MAKE_DIRECTORY "${taskDirectory}/EngineResources/Shader/Hlsl")
    file(WRITE "${taskDirectory}/EngineResources/Shader/Hlsl/StaticMesh.hlsl" "Old owned Shader input\n")
    file(WRITE "${taskDirectory}/dxcompiler.dll" "Old owned DXC library\n")
endforeach()
file(APPEND "${taskApp}/.cue-app-files" "EngineResources/Shader/Hlsl/StaticMesh.hlsl\ndxcompiler.dll\n")
file(WRITE "${taskApp}/LegacyGame.dll" "Old owned game DLL\n")
file(APPEND "${taskApp}/.cue-app-files" "LegacyGame.dll\n")
# 旧版が配布した PIX も、所有リストに載る File だけを Release から回収する
if(CUE_CONFIGURATION STREQUAL "Release")
    foreach(taskFile IN ITEMS WinPixEventRuntime.dll WinPixEventRuntime-MIT.txt WinPixEventRuntime-ThirdPartyNotices.txt)
        file(WRITE "${taskApp}/${taskFile}" "Previously packaged PIX\n")
        file(APPEND "${taskApp}/.cue-app-files" "${taskFile}\n")
    endforeach()
endif()
file(WRITE "${taskApp}/UserNote.txt" "User file must remain\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameAppPackage RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
if(NOT taskResult EQUAL 0)
    message(FATAL_ERROR "Game App repackaging failed: ${taskOutput}\n${taskError}")
endif()
string(REGEX MATCHALL "Cue App package:" taskPublications "${taskOutput}")
list(LENGTH taskPublications taskCount)
if(NOT taskCount EQUAL 1)
    message(FATAL_ERROR "Game App Package must publish only once: ${taskOutput}")
endif()
file(SHA256 "${taskArtifacts}/Libraries/OtherGameStatic.lib" taskCurrentStaticHash)
file(SHA256 "${taskArtifacts}/Runtime/OtherGame.dll" taskCurrentModuleHash)
file(READ "${taskArtifacts}/GameModule.cuebuild" taskArtifactManifest)
if(taskCurrentStaticHash STREQUAL taskPreviousStaticHash
   OR NOT taskArtifactManifest MATCHES "staticLibrarySha256=${taskCurrentStaticHash}\n"
   OR NOT taskArtifactManifest MATCHES "moduleSha256=${taskCurrentModuleHash}\n")
    message(FATAL_ERROR "App build did not republish matching game artifact hashes")
endif()
file(SHA256 "${taskApp}/Content/Assets.cuepak" taskRebuiltPack)
file(SHA256 "${taskStagedApp}/Content/Assets.cuepak" taskRebuiltStage)
if(taskRebuiltPack STREQUAL taskOldPack OR NOT taskRebuiltPack STREQUAL taskRebuiltStage)
    message(FATAL_ERROR "Game App repackaging ignored a changed scene")
endif()
if(EXISTS "${taskApp}/LegacyGame.dll" OR NOT EXISTS "${taskApp}/UserNote.txt"
   OR EXISTS "${taskApp}/Content/Scenes/Start.cuescene" OR EXISTS "${taskStagedApp}/Content/Scenes/Start.cuescene"
   OR EXISTS "${taskApp}/dxcompiler.dll" OR EXISTS "${taskStagedApp}/dxcompiler.dll"
   OR EXISTS "${taskApp}/EngineResources/Shader/Hlsl/StaticMesh.hlsl"
   OR EXISTS "${taskStagedApp}/EngineResources/Shader/Hlsl/StaticMesh.hlsl")
    message(FATAL_ERROR "Game App repackaging did not limit cleanup to the previous owned payload")
endif()
if(CUE_CONFIGURATION STREQUAL "Release")
    foreach(taskFile IN ITEMS WinPixEventRuntime.dll WinPixEventRuntime-MIT.txt WinPixEventRuntime-ThirdPartyNotices.txt)
        if(EXISTS "${taskApp}/${taskFile}")
            message(FATAL_ERROR "Release repackaging retained previously owned PIX: ${taskFile}")
        endif()
    endforeach()
endif()
# 新しい Pack を用意してから exe の Compile が失敗した場合、Link 出力に旧 Marker を残さない
file(READ "${taskEngine}/Main.cpp" taskValidMain)
file(APPEND "${taskEngine}/Main.cpp" "\n#error Simulated failure after cook\n")
file(WRITE "${taskScene}"
    "formatVersion=22\nsceneId=f949fddd-d27b-4fd4-9ebe-48a220f7ff42\nname=After failed link\n${taskSceneAssets}")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(SHA256 "${taskApp}/Content/Assets.cuepak" taskPreservedPack)
if(taskResult EQUAL 0 OR EXISTS "${taskStagedApp}/GamePackage.cuepackage"
   OR NOT EXISTS "${taskApp}/GamePackage.cuepackage" OR NOT taskPreservedPack STREQUAL taskRebuiltPack)
    message(FATAL_ERROR "Failed App compile left inconsistent startup files: ${taskOutput}\n${taskError}")
endif()
file(WRITE "${taskEngine}/Main.cpp" "${taskValidMain}")
# Copy 途中の失敗では完成 Marker を残さない。Fixture 内の File だけを Directory に置き換えて再現する
file(REMOVE "${taskApp}/Content/Assets.cuepak")
file(MAKE_DIRECTORY "${taskApp}/Content/Assets.cuepak")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameAppPackage RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
if(taskResult EQUAL 0 OR EXISTS "${taskApp}/GamePackage.cuepackage")
    message(FATAL_ERROR "Game App copy failure left a completed package marker")
endif()
# Directory は Fixture 内の別名へ移し、再帰削除を使わず再試行を確認する
file(RENAME "${taskApp}/Content/Assets.cuepak" "${taskApp}/Content/BlockedPackDirectory")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameAppPackage RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
if(NOT taskResult EQUAL 0 OR NOT EXISTS "${taskApp}/GamePackage.cuepackage")
    message(FATAL_ERROR "Game App publication could not recover after a copy failure: ${taskOutput}\n${taskError}")
endif()
execute_process(COMMAND "${taskApp}/123Game.exe" WORKING_DIRECTORY "${taskRoot}"
    RESULT_VARIABLE taskResult TIMEOUT 5)
if(NOT taskResult EQUAL 0)
    message(FATAL_ERROR "Game App linked against its static game could not run independently")
endif()
message(STATUS "Game App static build and publication passed: ${taskApp}")
file(READ "${taskLegacyOutput}/UserNote.txt" taskLegacyNote)
if(NOT taskLegacyNote STREQUAL "Previous output must remain\n")
    message(FATAL_ERROR "App publication changed the previous Player directory")
endif()

# Build Tree 作成後の初回設定で再構成され、内部名とは独立した日本語名で配布される
set(taskAppSettings "${taskGame}/AppBuildSettings.cueappsettings")
set(taskTitle "4344_おきどころダンジョン; $<literal title>")
set(taskExe "4344_おきどころダンジョン")
file(WRITE "${taskAppSettings}" "formatVersion=1\nwindowTitle=${taskTitle}\nexecutableName=${taskExe}\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
if(NOT taskResult EQUAL 0 OR EXISTS "${taskApp}/123Game.exe"
   OR NOT EXISTS "${taskApp}/${taskExe}.exe" OR NOT EXISTS "${taskStagedExecutable}")
    message(FATAL_ERROR "Custom executable publication failed: ${taskOutput}\n${taskError}")
endif()
file(READ "${taskApp}/GameStartup.cueapp" taskStartup)
string(FIND "${taskStartup}" "windowTitle=${taskTitle}\n" taskTitlePosition)
if(taskTitlePosition EQUAL -1 OR NOT taskStartup MATCHES "applicationName=123Game\n"
   OR NOT taskStartup MATCHES "streamingGpuTextureMiB=256\n" OR taskStartup MATCHES "lightingMode="
   OR taskStartup MATCHES "useScreenEdgeLod=|useBillboardLod=|vignette=")
    message(FATAL_ERROR "Custom app title or internal package identity was lost: ${taskStartup}")
endif()
execute_process(COMMAND "${taskApp}/${taskExe}.exe" WORKING_DIRECTORY "${taskApp}"
    RESULT_VARIABLE taskResult TIMEOUT 5)
if(NOT taskResult EQUAL 0)
    message(FATAL_ERROR "Renamed Game App could not start: ${taskResult}")
endif()

# 描画設定を変更しても、配置済み App と F5 の起動設定だけを更新する
file(SHA256 "${taskApp}/Content/Assets.cuepak" taskPackBeforeBudget)
set(taskPostProcess "1,-2.1,0.75,1,0,5,0,0,0,0,0,0,0,0.4,0.2,0,0.1,35,0,0,0,0,0,1,1,0,0,1")
file(WRITE "${taskAppSettings}"
    "formatVersion=6\nwindowTitle=${taskTitle}\nexecutableName=${taskExe}\nstreamingGpuTextureMiB=384\nlightingMode=deferred\n"
    "useScreenEdgeLod=true\nuseBillboardLod=false\nvignette=true\npostProcess=${taskPostProcess}\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(READ "${taskApp}/GameStartup.cueapp" taskBudgetStartup)
file(READ "${taskStagedApp}/GameStartup.cueapp" taskStagedBudgetStartup)
file(SHA256 "${taskApp}/Content/Assets.cuepak" taskPackAfterBudget)
if(NOT taskResult EQUAL 0 OR NOT taskBudgetStartup MATCHES "streamingGpuTextureMiB=384\n"
   OR NOT taskBudgetStartup MATCHES "lightingMode=deferred\n"
   OR NOT taskBudgetStartup MATCHES "useScreenEdgeLod=true\nuseBillboardLod=false\n"
   OR NOT taskBudgetStartup MATCHES "vignette=true\n"
   OR NOT taskBudgetStartup MATCHES "postProcess=${taskPostProcess}\n"
   OR NOT taskStagedBudgetStartup STREQUAL taskBudgetStartup OR NOT taskPackAfterBudget STREQUAL taskPackBeforeBudget)
    message(FATAL_ERROR "App graphics options were not republished: ${taskOutput}\n${taskError}")
endif()

# 内部倍率・下限・GPU 予算を指定した形式でも配布用と F5 用が一致する
string(REGEX REPLACE "^1," "2," taskScaledPost "${taskPostProcess}")
string(APPEND taskScaledPost ",0.85,0.6,12.5,1")
file(READ "${taskAppSettings}" taskSettingsText)
string(REPLACE "${taskPostProcess}" "${taskScaledPost}" taskSettingsText "${taskSettingsText}")
file(WRITE "${taskAppSettings}" "${taskSettingsText}")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(READ "${taskApp}/GameStartup.cueapp" taskScaledStartup)
file(READ "${taskStagedApp}/GameStartup.cueapp" taskStagedScaledStartup)
string(FIND "${taskScaledStartup}" "postProcess=${taskScaledPost}\n" taskScaledPosition)
if(NOT taskResult EQUAL 0 OR taskScaledPosition EQUAL -1 OR NOT taskStagedScaledStartup STREQUAL taskScaledStartup)
    message(FATAL_ERROR "App render scale was not republished: ${taskOutput}\n${taskError}")
endif()

# v3 の画質パラメーターを変更したときも配布先まで反映する
string(REGEX REPLACE "^2," "3," taskQualityPost "${taskScaledPost}")
string(APPEND taskQualityPost ",1.25,75,0.78,0.5,0.2")
string(REPLACE "${taskScaledPost}" "${taskQualityPost}" taskSettingsText "${taskSettingsText}")
file(WRITE "${taskAppSettings}" "${taskSettingsText}")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(READ "${taskApp}/GameStartup.cueapp" taskQualityStartup)
file(READ "${taskStagedApp}/GameStartup.cueapp" taskStagedQualityStartup)
string(FIND "${taskQualityStartup}" "postProcess=${taskQualityPost}\n" taskQualityPosition)
if(NOT taskResult EQUAL 0 OR taskQualityPosition EQUAL -1 OR NOT taskStagedQualityStartup STREQUAL taskQualityStartup)
    message(FATAL_ERROR "Screen effect settings missing ${taskOutput}\n${taskError}")
endif()

# v4 の天候だけ変えた場合も F5 と配布先の設定を一致させる
string(REGEX REPLACE "^3," "4," taskWeatherPost "${taskQualityPost}")
string(APPEND taskWeatherPost ",5,20,40,1,0.1,2,0.2,1,0.99,120,60,0,0,250,0,0.59,0.72,0.84,1,0.6,0.8,0.7,-2,0.6,0.6,1,1,2,1")
string(REPLACE "${taskQualityPost}" "${taskWeatherPost}" taskSettingsText "${taskSettingsText}")
file(WRITE "${taskAppSettings}" "${taskSettingsText}")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(READ "${taskApp}/GameStartup.cueapp" taskWeatherStartup)
file(READ "${taskStagedApp}/GameStartup.cueapp" taskStagedWeatherStartup)
string(FIND "${taskWeatherStartup}" "postProcess=${taskWeatherPost}\n" taskWeatherPosition)
if(NOT taskResult EQUAL 0 OR taskWeatherPosition EQUAL -1 OR NOT taskStagedWeatherStartup STREQUAL taskWeatherStartup)
    message(FATAL_ERROR "Weather settings missing ${taskOutput}\n${taskError}")
endif()

# 太陽時刻と局所霧を含む現行形式が F5 と製品の両方に届くことを確かめる
string(REGEX REPLACE "^4," "5," taskSolarPost "${taskWeatherPost}")
string(APPEND taskSolarPost ",1,18.25,-15,0,0,6,0.45")
string(REPLACE "${taskWeatherPost}" "${taskSolarPost}" taskSettingsText "${taskSettingsText}")
string(REPLACE "formatVersion=6" "formatVersion=7" taskSettingsText "${taskSettingsText}")
set(taskDisplay "1920,1080,120,2,1,144,16,10,1,0")
file(WRITE "${taskAppSettings}" "${taskSettingsText}display=${taskDisplay}\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(READ "${taskApp}/GameStartup.cueapp" taskDisplayStartup)
file(READ "${taskStagedApp}/GameStartup.cueapp" taskStagedDisplayStartup)
string(FIND "${taskDisplayStartup}" "postProcess=${taskSolarPost}\n" taskSolarPosition)
if(NOT taskResult EQUAL 0 OR taskSolarPosition EQUAL -1 OR NOT taskDisplayStartup MATCHES "display=${taskDisplay}\n" OR
   NOT taskDisplayStartup MATCHES "windowWidth=1920\nwindowHeight=1080\ntargetFramesPerSecond=120\n" OR
   NOT taskStagedDisplayStartup STREQUAL taskDisplayStartup)
    message(FATAL_ERROR "Display settings missing ${taskOutput}\n${taskError}")
endif()

# v8 の読み込み予算は旧設定を保ちながら製品と F5 の両方に渡す
string(REPLACE "formatVersion=7" "formatVersion=8" taskSettingsText "${taskSettingsText}")
file(WRITE "${taskAppSettings}" "${taskSettingsText}display=${taskDisplay}\n"
     "streamingMaxQueued=17\nstreamingCpuCacheMiB=0\nsceneResources=0,512,0\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(READ "${taskApp}/GameStartup.cueapp" taskStreamingStartup)
file(READ "${taskStagedApp}/GameStartup.cueapp" taskStagedStreamingStartup)
if(NOT taskResult EQUAL 0 OR NOT taskStreamingStartup MATCHES "streamingMaxQueued=17\nstreamingCpuCacheMiB=0\n"
   OR NOT taskStreamingStartup MATCHES "sceneResources=0,512,0\n"
   OR NOT taskStreamingStartup MATCHES "display=${taskDisplay}\n"
   OR NOT taskStagedStreamingStartup STREQUAL taskStreamingStartup)
    message(FATAL_ERROR "Streaming settings missing ${taskOutput}\n${taskError}")
endif()

# 未管理の同名ファイルと衝突したら、旧配布物とその完成マーカーを維持する
file(WRITE "${taskApp}/UserGame.exe" "Unowned file\n")
file(WRITE "${taskAppSettings}" "formatVersion=1\nwindowTitle=\nexecutableName=UserGame\n")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${taskBuild}" --config "${CUE_CONFIGURATION}"
    --target Cue.GameApp RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
file(READ "${taskApp}/UserGame.exe" taskUserPayload)
if(taskResult EQUAL 0 OR NOT taskUserPayload STREQUAL "Unowned file\n"
   OR NOT EXISTS "${taskApp}/GamePackage.cuepackage" OR NOT EXISTS "${taskApp}/${taskExe}.exe")
    message(FATAL_ERROR "Custom executable name overwrote an unowned file: ${taskOutput}\n${taskError}")
endif()

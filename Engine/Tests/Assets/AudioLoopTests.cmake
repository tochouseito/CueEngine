# 実行時と同じ 8 Frame の無音 WAV を使い、外部編集された .cuesound も Cook が再検査する
file(MAKE_DIRECTORY "${CUE_FIXTURE_ROOT}/Source" "${CUE_FIXTURE_ROOT}/Content")
execute_process(COMMAND "${CUE_TEST_EXE}" --check-loop "${CUE_FIXTURE_ROOT}/Source/Loop.wav"
    COMMAND_ERROR_IS_FATAL ANY)
file(WRITE "${CUE_FIXTURE_ROOT}/Startup.cuescene" [=[formatVersion=16
sceneId=2e6e88c2-1900-4ad9-be5e-000000000004
name=Startup

[object 2e6e88c2-1900-4ad9-be5e-000000000005]
name=Speaker
transform.position=0,0,0
transform.rotation=0,0,0,1
transform.scale=1,1,1
audio.clipAssetId=684a12cd-963f-459b-a07d-6c578ed0f682
audio.volume=1
audio.playOnStart=true
audio.loop=false
]=])
set(taskPack "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak")
foreach(taskStart IN ITEMS 1 8)
    file(WRITE "${CUE_FIXTURE_ROOT}/Source/Loop.cuesound"
        "formatVersion=1\nassetId=684a12cd-963f-459b-a07d-6c578ed0f682\nsource=Loop.wav\n"
        "loopStartFrame=${taskStart}\nloopEndFrame=0\n")
    execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
        -AssetCooker "${CUE_ASSET_COOKER}" -ContentRoot "${CUE_FIXTURE_ROOT}/Source" -OutputFile "${taskPack}"
        -StartupScene "${CUE_FIXTURE_ROOT}/Startup.cuescene" -ToolCache "${CUE_FIXTURE_ROOT}/Tools" -PackStartupScene
        RESULT_VARIABLE taskResult OUTPUT_VARIABLE taskOutput ERROR_VARIABLE taskError)
    if(taskStart EQUAL 1)
        if(NOT taskResult EQUAL 0)
            message(FATAL_ERROR "Valid loop rejected: ${taskOutput} ${taskError}")
        endif()
        file(SHA256 "${taskPack}" taskBefore)
    else()
        file(SHA256 "${taskPack}" taskAfter)
        if(taskResult EQUAL 0 OR NOT "${taskError}${taskOutput}" MATCHES "Audio.clip.loop_range"
           OR NOT taskBefore STREQUAL taskAfter)
            message(FATAL_ERROR "Invalid loop accepted or previous pack lost: ${taskOutput} ${taskError}")
        endif()
    endif()
endforeach()

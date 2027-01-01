# Timeline の参照だけで音源・Effect・Prefab の解決が必要になる最小の制作データ
set(source "${CUE_FIXTURE_ROOT}/Source")
set(scene "${CUE_FIXTURE_ROOT}/Startup.cuescene")
set(pack "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak")
file(MAKE_DIRECTORY "${source}" "${CUE_FIXTURE_ROOT}/Content")
file(COPY "${CUE_SOURCE_ROOT}/Samples/RotateCube/Content/Effects/SparkArc.cuefx"
          "${CUE_SOURCE_ROOT}/Samples/SpatialAudio/Content/Sounds/Impact.cuesound"
          "${CUE_SOURCE_ROOT}/Samples/SpatialAudio/Content/Sounds/Impact.wav" DESTINATION "${source}")
file(WRITE "${source}/Enemy.cueprefab" [=[prefabVersion=1
prefabId=33200000-0000-4000-8000-000000000002
name=Enemy

[object 33200000-0000-4000-8000-000000000003]
name=Root
]=])
set(sequence [=[formatVersion=28
sceneId=33200000-0000-4000-8000-000000000001
name=Timeline
timeline=33200000-0000-4000-8000-000000000004|distance|10|33200000-0000-4000-8000-000000000005|Flight
timeline.track=33200000-0000-4000-8000-000000000006|33200000-0000-4000-8000-000000000005|Formation
timeline.event=33200000-0000-4000-8000-000000000007|prefab|0.5|2|Gate|33200000-0000-4000-8000-000000000002|Enemy
timeline.event=33200000-0000-4000-8000-000000000008|effect|3.5|0||178765ad-ae17-4438-945b-1bf0dcd2cf6f|Flash
timeline=33200000-0000-4000-8000-000000000009|seconds|5||Music
timeline.track=33200000-0000-4000-8000-000000000010||SE
timeline.event=33200000-0000-4000-8000-000000000011|audio|0|0||b0a1188f-ec2f-4460-a78a-6c46cbb38289|Impact

[object 33200000-0000-4000-8000-000000000005]
name=Rail
spline.path=open|linear,0,0,0,0,0,0,0,0,0|linear,10,0,0,0,0,0,0,0,0
spline.motion=once,1,1|3,Gate
]=])

function(check_timeline text expected)
    file(WRITE "${scene}" "${text}")
    execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
        -AssetCooker "${CUE_ASSET_COOKER}" -ContentRoot "${source}" -OutputFile "${pack}"
        -StartupScene "${scene}" -ToolCache "${CUE_FIXTURE_ROOT}/Tools" -PackStartupScene
        RESULT_VARIABLE result ERROR_VARIABLE error)
    if(expected STREQUAL "")
        if(NOT result EQUAL 0)
            message(FATAL_ERROR "Timeline Cook failed: ${error}")
        endif()
    else()
        file(SHA256 "${pack}" after)
        if(result EQUAL 0 OR NOT error MATCHES "${expected}" OR NOT after STREQUAL original)
            message(FATAL_ERROR "Expected '${expected}' and intact Pack: ${error}")
        endif()
    endif()
endfunction()

# Spline も外部参照も持たない Scene で Timeline 単独の検証が働くことを確認する
set(seconds [=[formatVersion=28
sceneId=33200000-0000-4000-8000-000000000001
name=Signal
timeline=33200000-0000-4000-8000-000000000009|seconds|5||Cut
timeline.track=33200000-0000-4000-8000-000000000010||UI
timeline.event=33200000-0000-4000-8000-000000000011|signal|5|0|||End
]=])
check_timeline("${seconds}" "")
file(SHA256 "${pack}" original)
string(REPLACE "|5|0|||" "|5|1|||" broken "${seconds}")
check_timeline("${broken}" "timeline[.]interval")

check_timeline("${sequence}" "")
file(SHA256 "${pack}" original)
execute_process(COMMAND "${CUE_TEST_EXE}" --timeline "${CUE_FIXTURE_ROOT}" COMMAND_ERROR_IS_FATAL ANY)
string(REPLACE "|3,Gate" "" broken "${sequence}")
check_timeline("${broken}" "marker_missing")
string(REPLACE "000000000002|Enemy" "000000000012|Enemy" broken "${sequence}")
check_timeline("${broken}" "Timeline prefab is missing")
string(REPLACE "178765ad-ae17-4438-945b-1bf0dcd2cf6f" "33200000-0000-4000-8000-000000000002" broken "${sequence}")
check_timeline("${broken}" "Timeline Effect is missing")
# 配置元がなくても展開済みの Object を使える。Timeline と共存しても v28 に戻さない
set(binding [=[prefab.sourceId=33700000-0000-4000-8000-000000000001
prefab.link=33700000-0000-4000-8000-000000000002|33700000-0000-4000-8000-000000000001|33700000-0000-4000-8000-000000000003|transform|spline
]=])
check_timeline("${sequence}${binding}" "Invalid Scene prefab link")
string(REPLACE "formatVersion=28" "formatVersion=29" linked "${sequence}${binding}")
check_timeline("${linked}" "")
execute_process(COMMAND "${CUE_TEST_EXE}" --timeline-linked "${CUE_FIXTURE_ROOT}" COMMAND_ERROR_IS_FATAL ANY)
file(SHA256 "${pack}" original)
# 新しいキーだけを含む場合も Scene の検証を必ず通し、不正な対応では以前の Pack を保持する
set(linkOnly [=[formatVersion=29
sceneId=33200000-0000-4000-8000-000000000001
name=Broken
[object 33200000-0000-4000-8000-000000000005]
name=Rail
prefab.link=bad
]=])
check_timeline("${linkOnly}" "prefab_link")
# 原本が Scene に残っていても過去の参照を Cook 依存に加えない
set(baseline [=[prefab.baseline=33700000-0000-4000-8000-000000000002|prefabVersion=3\nprefabId=33700000-0000-4000-8000-000000000001\nname=Rail\n[object 33700000-0000-4000-8000-000000000003]\nname=Rail\nmesh.assetId=33800000-0000-4000-8000-000000000088\n
]=])
string(REPLACE "formatVersion=29" "formatVersion=30" current "${linked}")
string(REPLACE "[object " "${baseline}[object " current "${current}")
check_timeline("${current}" "")
execute_process(COMMAND "${CUE_TEST_EXE}" --timeline-baseline "${CUE_FIXTURE_ROOT}" COMMAND_ERROR_IS_FATAL ANY)
file(SHA256 "${pack}" original)
string(REPLACE "prefabId=337" "prefabId=338" broken "${current}")
check_timeline("${broken}" "prefab_baseline")
# 検証後に Fixture を有効な Scene に戻す
file(WRITE "${scene}" "${current}")

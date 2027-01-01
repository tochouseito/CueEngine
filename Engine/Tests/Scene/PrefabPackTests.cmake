# 起動 Scene が参照していない Prefab も、製品 Runtime から Asset ID で生成できることを確かめる
file(MAKE_DIRECTORY "${CUE_FIXTURE_ROOT}/Source" "${CUE_FIXTURE_ROOT}/Content")
# 前回の実行が中断されていても、索引作成前に画像とメタデータをそろえる
set(skyId "2e6e88c2-1900-4ad9-be5e-000000000097")
set(sky "${CUE_FIXTURE_ROOT}/Source/Limit.dds")
execute_process(COMMAND "${CUE_TEST_EXE}" --cubemap "${sky}" COMMAND_ERROR_IS_FATAL ANY)
file(WRITE "${sky}.cuemeta" "version=1\nassetId=${skyId}\ntype=Texture\ncolorSpace=Linear\n")
# 2 枚の異なる画素と 1 枚あたり 80 PCM フレームの音声で実際の Cook を通す
file(WRITE "${CUE_FIXTURE_ROOT}/Source/Intro.cuevideo" [=[formatVersion=1
assetId=2e6e88c2-1900-4ad9-be5e-000000000006
picture=Intro.bgr
audio=Intro.pcm
width=1
height=1
fps=100
frameCount=2
sampleRate=8000
channels=1
]=])
file(WRITE "${CUE_FIXTURE_ROOT}/Source/Intro.bgr" "ABCDEF")
string(REPEAT "AB" 160 pcm)
file(WRITE "${CUE_FIXTURE_ROOT}/Source/Intro.pcm" "${pcm}")
file(WRITE "${CUE_FIXTURE_ROOT}/Startup.cuescene" [=[formatVersion=16
sceneId=2e6e88c2-1900-4ad9-be5e-000000000004
name=Startup
ambientLight.color=1,1,1
ambientLight.intensity=0.3

[object 2e6e88c2-1900-4ad9-be5e-000000000005]
name=Sun
transform.position=0,0,0
transform.rotation=0,0,0,1
transform.scale=1,1,1
pointLight.color=1,0.5,0.25
pointLight.intensity=2
pointLight.range=3.5
pointLight.castsShadow=true
directionalLight.color=1,0.75,0.5
directionalLight.intensity=0.4
directionalLight.castsShadow=true
spotLight.color=0.5,0.75,1
spotLight.intensity=1.25
spotLight.range=8
spotLight.innerAngleDegrees=10
spotLight.outerAngleDegrees=30
spotLight.castsShadow=true
]=])
file(WRITE "${CUE_FIXTURE_ROOT}/Source/Linked.cueprefab" [=[prefabVersion=12
prefabId=2e6e88c2-1900-4ad9-be5e-000000000001
name=Linked Cubes

[object 2e6e88c2-1900-4ad9-be5e-000000000002]
name=Child
parent=2e6e88c2-1900-4ad9-be5e-000000000003
transform.position=2,0,0
transform.rotation=0,0,0,1
transform.scale=1,1,1
mesh.assetId=cue://engine/mesh/cube

[object 2e6e88c2-1900-4ad9-be5e-000000000003]
name=Parent
collider.shape=sphere
collider.halfExtents=0.5,0.5,0.5
collider.offset=1,0,0
collider.radius=1.5
collider.halfHeight=0.5
collider.isTrigger=false
rigidBody.motion=static
rigidBody.mass=2.5
rigidBody.useGravity=false
transform.position=1,0,0
transform.rotation=0,0,0,1
transform.scale=1,1,1
pointLight.color=1,0.5,0.25
pointLight.intensity=2
pointLight.range=3.5
pointLight.castsShadow=true
directionalLight.color=0.25,0.5,1
directionalLight.intensity=0.6
directionalLight.castsShadow=true
spotLight.color=1,0.75,0.5
spotLight.intensity=0.5
spotLight.range=5
spotLight.innerAngleDegrees=5
spotLight.outerAngleDegrees=20
spotLight.castsShadow=true
]=])
execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
    -AssetCooker "${CUE_ASSET_COOKER}"
    -ContentRoot "${CUE_FIXTURE_ROOT}/Source" -OutputFile "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak"
    -StartupScene "${CUE_FIXTURE_ROOT}/Startup.cuescene" -ToolCache "${CUE_FIXTURE_ROOT}/Tools" -PackStartupScene
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CUE_TEST_EXE}" "${CUE_FIXTURE_ROOT}" COMMAND_ERROR_IS_FATAL ANY)

# 不正な半径を Cook で拒否し、既存の製品 Pack を保つ
file(READ "${CUE_FIXTURE_ROOT}/Source/Linked.cueprefab" original)
string(REPLACE "collider.radius=1.5" "collider.radius=0" invalid "${original}")
file(WRITE "${CUE_FIXTURE_ROOT}/Source/Linked.cueprefab" "${invalid}")
file(SHA256 "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak" taskValidPack)
execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
    -AssetCooker "${CUE_ASSET_COOKER}"
    -ContentRoot "${CUE_FIXTURE_ROOT}/Source" -OutputFile "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak"
    -StartupScene "${CUE_FIXTURE_ROOT}/Startup.cuescene" -ToolCache "${CUE_FIXTURE_ROOT}/Tools" -PackStartupScene
    RESULT_VARIABLE taskResult ERROR_VARIABLE taskError)
file(SHA256 "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak" taskAfterFailure)
if(taskResult EQUAL 0 OR NOT taskError MATCHES "Invalid physics field" OR NOT taskValidPack STREQUAL taskAfterFailure)
    message(FATAL_ERROR "Invalid shape did not preserve the previous Pack: ${taskError}")
endif()
file(WRITE "${CUE_FIXTURE_ROOT}/Source/Linked.cueprefab" "${original}")

# 未知の Component を Cook で拒否し、既存の製品 Pack を保つ
file(SHA256 "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak" taskValidPack)
file(APPEND "${CUE_FIXTURE_ROOT}/Source/Linked.cueprefab" "unsupported.field=value\n")
execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
    -AssetCooker "${CUE_ASSET_COOKER}"
    -ContentRoot "${CUE_FIXTURE_ROOT}/Source" -OutputFile "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak"
    -StartupScene "${CUE_FIXTURE_ROOT}/Startup.cuescene" -ToolCache "${CUE_FIXTURE_ROOT}/Tools" -PackStartupScene
    RESULT_VARIABLE taskResult ERROR_VARIABLE taskError)
file(SHA256 "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak" taskAfterFailure)
if(taskResult EQUAL 0 OR NOT taskError MATCHES "Unknown Prefab object field" OR NOT taskValidPack STREQUAL taskAfterFailure)
    message(FATAL_ERROR "Invalid Prefab did not preserve the previous Pack: ${taskError}")
endif()

# Script の遅延参照は型を照合する。参照解決に失敗した場合は正常な Pack を残す
function(check_references expected)
    set(pack "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak")
    file(SHA256 "${pack}" before)
    execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
        -AssetCooker "${CUE_ASSET_COOKER}"
        -ContentRoot "${CUE_FIXTURE_ROOT}/Source" -OutputFile "${pack}"
        -StartupScene "${CUE_FIXTURE_ROOT}/Startup.cuescene" -ToolCache "${CUE_FIXTURE_ROOT}/Tools" -PackStartupScene
        RESULT_VARIABLE result ERROR_VARIABLE error)
    file(SHA256 "${pack}" after)
    if(expected STREQUAL "")
        if(NOT result EQUAL 0 OR before STREQUAL after)
            message(FATAL_ERROR "Valid Script references were not cooked: ${error}")
        endif()
    elseif(result EQUAL 0 OR NOT error MATCHES "${expected}" OR NOT before STREQUAL after)
        message(FATAL_ERROR "Expected '${expected}' without replacing the Pack: ${error}")
    endif()
endfunction()

set(prefab "${CUE_FIXTURE_ROOT}/Source/Linked.cueprefab")
set(scene "${CUE_FIXTURE_ROOT}/Startup.cuescene")
file(READ "${scene}" startup)
# 新旧形式の混在を許可し、経路の不正値があれば以前の Pack を維持する
string(REPLACE "formatVersion=16" "formatVersion=27" railScene "${startup}")
string(REPLACE "prefabVersion=12" "prefabVersion=20" railPrefab "${original}")
set(pathField "spline.path=open|bezier,0,0,0,0,0,0,1,0,0|linear,4,0,0,1,0,0,0,0,0")
file(WRITE "${prefab}" "${railPrefab}${pathField}\n")
file(WRITE "${scene}" "${railScene}${pathField}\n")
check_references("")
file(APPEND "${scene}" "spline.motion=loop,1,2|3,Entry\n")
file(APPEND "${prefab}" "spline.motion=once,4,2|1,Gate\n")
file(APPEND "${prefab}" [=[
[object 2e6e88c2-1900-4ad9-be5e-000000000004]
name=Rail Camera
camera.projection=perspective
camera.fovYRadians=1
camera.near=0.1
camera.far=100
camera.rail=2e6e88c2-1900-4ad9-be5e-000000000003|2e6e88c2-1900-4ad9-be5e-000000000002|tangent|0.75,1,0,2,0,15
]=])
check_references("")
file(WRITE "${scene}" "${railScene}spline.motion=once,1,1\n")
check_references("Invalid component")
file(WRITE "${prefab}" "${railPrefab}${pathField}\nspline.motion=loop,2,-1\n")
file(WRITE "${scene}" "${railScene}${pathField}\n")
check_references("Invalid component")
file(WRITE "${prefab}" "${railPrefab}${pathField}\n")
file(WRITE "${scene}" "${railScene}${pathField}|bad\n")
check_references("Invalid component")
file(WRITE "${scene}" "${startup}")
file(WRITE "${prefab}" "${railPrefab}spline.path=closed|linear,0,0,0,0,0,0,0,0,0\n")
check_references("Invalid component")

# 半径の下限は Prefab でも Scene でも親の Scale を適用してから判定する
string(REPLACE "collider.radius=1.5" "collider.radius=0.00001" tiny "${original}")
file(WRITE "${prefab}" "${tiny}")
check_references("collider[.]radius")
string(REPLACE "collider.radius=1.5" "collider.radius=0.0001" boundary "${original}")
file(WRITE "${prefab}" "${boundary}")
check_references("")
string(REPLACE "transform.scale=1,1,1" "transform.scale=0.5,0.5,0.5" parent "${startup}")
string(APPEND parent "\n[object 2e6e88c2-1900-4ad9-be5e-000000000017]\nname=Small\n"
    "parent=2e6e88c2-1900-4ad9-be5e-000000000005\ncollider.shape=sphere\n"
    "collider.halfExtents=0.5,0.5,0.5\ncollider.offset=0,0,0\ncollider.halfHeight=0.5\ncollider.isTrigger=false\n")
file(WRITE "${scene}" "${parent}collider.radius=0.0001\n")
check_references("collider[.]radius")
file(WRITE "${scene}" "${parent}collider.radius=0.0002\n")
check_references("")
file(WRITE "${scene}" "${startup}")

set(script "script.2e6e88c2-1900-4ad9-be5e-000000000019")
set(fields "${script}.typeId=sample.Test\n${script}.schemaVersion=1\n${script}.enabled=true\n")
string(APPEND fields "${script}.property.model=asset:cue://engine/mesh/cube\n${script}.property.unset=scene:\n")
file(WRITE "${prefab}" "${original}${fields}${script}.property.room=scene:2e6e88c2-1900-4ad9-be5e-000000000004\n")
file(APPEND "${scene}" "${fields}${script}.property.spawn=prefab:2e6e88c2-1900-4ad9-be5e-000000000001\n")
check_references("")
file(APPEND "${prefab}" "${script}.property.wrongKind=scene:2e6e88c2-1900-4ad9-be5e-000000000001\n")
check_references("Script scene is missing")
file(WRITE "${prefab}" "${original}")
file(APPEND "${scene}" "${script}.property.missing=prefab:2e6e88c2-1900-4ad9-be5e-000000000099\n")
check_references("Script prefab is missing")
string(REPLACE "formatVersion=16" "formatVersion=21" withUi "${startup}")
file(WRITE "${scene}" "${withUi}ui.element=6,0,0,0,0.1,0.1,0.25,0.2,0,0\nui.textureAssetId=2e6e88c2-1900-4ad9-be5e-000000000099\n")
check_references("Texture is missing")
file(WRITE "${scene}" "${startup}")

# 元の 2 個を含めて 4,097 個。本文サイズ上限内なら個数だけで拒否しない
set(large "${original}")
foreach(index RANGE 100001 104095)
    string(APPEND large "\n[object 2e6e88c2-1900-4ad9-be5e-000000${index}]\nname=Object${index}\n")
endforeach()
file(WRITE "${prefab}" "${large}")
check_references("")
file(WRITE "${prefab}" "${original}")

# 8 MiB の Scene に Cook 専用の IBL 行を追加しても、製品の索引と本文を両方読める
string(REPLACE "formatVersion=16" "formatVersion=20" withIbl "${startup}")
file(WRITE "${scene}" "skybox.textureAssetId=${skyId}\nskybox.rotationRadians=0\nskybox.intensity=1\n"
    "skybox.diffuseIbl=true\nskybox.diffuseIblIntensity=1\nskybox.specularIbl=true\nskybox.specularIblIntensity=1\n"
    "${withIbl}")
foreach(definition IN ITEMS "${scene}" "${prefab}")
    file(SIZE "${definition}" length)
    math(EXPR padding "8 * 1024 * 1024 - ${length} - 1")
    string(REPEAT "x" ${padding} comment)
    file(APPEND "${definition}" "#${comment}")
endforeach()
check_references("")
execute_process(COMMAND "${CUE_TEST_EXE}" "${CUE_FIXTURE_ROOT}" --limits COMMAND_ERROR_IS_FATAL ANY)

# 本文が 1 Byte 超過したときは IBL の領域を流用できず、前の Pack を維持する
file(APPEND "${prefab}" "x")
check_references("Prefab size is invalid")
file(WRITE "${prefab}" "${original}")
file(APPEND "${scene}" "x")
check_references("Scene size is invalid")
file(WRITE "${scene}" "${startup}")

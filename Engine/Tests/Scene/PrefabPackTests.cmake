# 起動 Scene が参照していない Prefab も、製品 Runtime から Asset ID で生成できることを確かめる
file(MAKE_DIRECTORY "${CUE_FIXTURE_ROOT}/Source" "${CUE_FIXTURE_ROOT}/Content")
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
    -ContentRoot "${CUE_FIXTURE_ROOT}/Source" -OutputFile "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak"
    -StartupScene "${CUE_FIXTURE_ROOT}/Startup.cuescene" -ToolCache "${CUE_FIXTURE_ROOT}/Tools" -PackStartupScene
    RESULT_VARIABLE taskResult ERROR_VARIABLE taskError)
file(SHA256 "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak" taskAfterFailure)
if(taskResult EQUAL 0 OR NOT taskError MATCHES "Unknown Prefab object field" OR NOT taskValidPack STREQUAL taskAfterFailure)
    message(FATAL_ERROR "Invalid Prefab did not preserve the previous Pack: ${taskError}")
endif()

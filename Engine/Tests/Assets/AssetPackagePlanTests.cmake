# プレビューの選別結果と、同じプロジェクトで生成した Pack の索引・直接依存を照合する
cmake_minimum_required(VERSION 3.25)
set(content "${CUE_FIXTURE_ROOT}/Content")
set(startup "${content}/Boot.cuescene")
set(manifest "${content}/PackageAssets.cueinclude")
set(plan "${CUE_FIXTURE_ROOT}/Preview/Plan.tsv")
set(pack "${CUE_FIXTURE_ROOT}/Product/Assets.cuepak")
file(MAKE_DIRECTORY "${content}/Images")
set(sceneId 00000000-1111-4000-8000-000000000001)
set(texture 10000000-1111-4000-8000-000000000001)
set(legacy 10000000-1111-4000-8000-000000000002)
set(unused 20000000-1111-4000-8000-000000000003)
set(model 21f20640-188e-4212-ba01-43431bd4fa9e)
set(material 39ff8fa7-1137-44f4-9084-16cf94ebfe2c)
set(automatic 40000000-1111-4000-8000-000000000004)
set(audio 80000000-1111-4000-8000-000000000008)
set(child 90000000-1111-4000-8000-000000000001)
set(parent 90000000-1111-4000-8000-000000000002)
set(missing 90000000-1111-4000-8000-000000000003)

# 最小の BC1 画像と無音 PCM を作る。実行環境の Texconv や Audio Device には依存しない
file(WRITE "${CUE_FIXTURE_ROOT}/Fixture.ps1" [=[
$ErrorActionPreference = 'Stop'
$bytes = [byte[]]::new(152)
[Text.Encoding]::ASCII.GetBytes('DDS ').CopyTo($bytes, 0)
[Text.Encoding]::ASCII.GetBytes('DXT1').CopyTo($bytes, 84)
foreach ($field in @{4=124; 12=4; 16=4; 20=8; 28=3; 76=32; 80=4}.GetEnumerator())
{
    [BitConverter]::GetBytes([uint32]$field.Value).CopyTo($bytes, $field.Key)
}
[IO.File]::WriteAllBytes((Join-Path $PSScriptRoot 'Content/Images/色.dds'), $bytes)
[IO.File]::WriteAllBytes((Join-Path $PSScriptRoot 'Content/Images/Legacy.dds'), $bytes)
$wave = [Convert]::FromHexString('524946463400000057415645666D74201000000001000100401F0000803E0000020010006461746110000000')
[IO.File]::WriteAllBytes((Join-Path $PSScriptRoot 'Content/Clip.wav'), ($wave + [byte[]]::new(16)))
]=])
execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_FIXTURE_ROOT}/Fixture.ps1"
    COMMAND_ERROR_IS_FATAL ANY)
file(WRITE "${content}/Images/色.dds.cuemeta" "version=1\nassetId=${texture}\ntype=Texture\ncolorSpace=sRGB\n")
file(WRITE "${content}/Images/Legacy.dds.cuemeta"
    "version=1\nassetId=${legacy}\ntype=Texture\ncolorSpace=sRGB\nincludeInPackage=true\n")
file(WRITE "${content}/Clip.cuesound" "formatVersion=1\nassetId=${audio}\nsource=Clip.wav\n")
file(WRITE "${startup}" "formatVersion=16\nsceneId=${sceneId}\nname=Startup\n"
    "\n[object 00000000-1111-4000-8000-000000000002]\nname=Cube\n"
    "transform.position=0,0,0\ntransform.rotation=0,0,0,1\ntransform.scale=1,1,1\n"
    "mesh.assetId=cue://engine/mesh/cube\nmaterial.assetId=${automatic}\n")
file(WRITE "${content}/Auto.cuemat" "version=1\nassetId=${automatic}\ntype=Material\nbaseColor=1,1,1,1\n")
file(COPY_FILE "${CUE_SOURCE_ROOT}/Engine/Tests/EditorHost/Fixtures/Actors/Content/Models/Marker.cuemodel"
    "${content}/Marker.cuemodel")
foreach(id IN ITEMS "${material}" "${unused}")
    file(WRITE "${content}/${id}.cuemat"
        "version=1\nassetId=${id}\ntype=Material\nbaseColor=1,1,1,1\nbaseColorTexture=${texture}\n")
endforeach()

# 親 Effect の明示指定だけで子 Effect、Model、既定 Material、画像が順に必要になる
file(READ "${CUE_SOURCE_ROOT}/Samples/RotateCube/Content/Effects/SparkArc.cuefx" source)
string(FIND "${source}" "emitter.1.name=" second)
string(SUBSTRING "${source}" 0 ${second} first)
string(REPLACE "emitterCount=12" "emitterCount=1" first "${first}")
string(REPLACE "178765ad-ae17-4438-945b-1bf0dcd2cf6f" "${child}" childText "${first}")
string(REPLACE ",group," ",emitter," childText "${childText}")
string(REPLACE "renderMode=sprite" "renderMode=mesh" childText "${childText}")
file(WRITE "${content}/Child.cuefx" "${childText}emitter.0.modelAssetId=${model}\n")
string(REPLACE "178765ad-ae17-4438-945b-1bf0dcd2cf6f" "${parent}" parentText "${first}")
string(REPLACE ",group," ",effect," parentText "${parentText}")
file(WRITE "${content}/Parent.cuefx" "${parentText}emitter.0.assetId=${child}\n")

function(run_cook output expected)
    execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
        -ContentRoot "${content}" -StartupScene "${startup}" -ToolCache "${CUE_FIXTURE_ROOT}/Tools"
        -AssetCooker "${CUE_ASSET_COOKER}" -OutputFile "${output}" -PackStartupScene ${ARGN}
        RESULT_VARIABLE status OUTPUT_VARIABLE log ERROR_VARIABLE error)
    if(expected STREQUAL "ok")
        if(NOT status EQUAL 0)
            message(FATAL_ERROR "Cook failed: ${log} ${error}")
        endif()
    elseif(status EQUAL 0 OR NOT error MATCHES "${expected}")
        message(FATAL_ERROR "Expected failure ${expected}: ${log} ${error}")
    endif()
endfunction()

function(check_row id kind explicit included reason parents path)
    set(row "${id}\t${kind}\t${explicit}\t${included}\t${reason}\t${parents}\t${path}\n")
    string(FIND "${rows}" "\n${row}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Missing package plan row ${row} in ${rows}")
    endif()
endfunction()

file(REMOVE "${manifest}" "${pack}")
# 初回は Editor が使うプロセスと同じ経路で、別の作業ディレクトリから呼び出す
execute_process(COMMAND "${CMAKE_COMMAND}" -P "${CUE_SOURCE_ROOT}/cmake/PreviewGameAssets.cmake"
    "${content}" "${startup}" "${CUE_ASSET_COOKER}" "${plan}"
    WORKING_DIRECTORY "${CUE_FIXTURE_ROOT}" ENCODING UTF-8 COMMAND_ERROR_IS_FATAL ANY)
file(READ "${plan}" rows)
if(NOT rows MATCHES "^formatVersion=1\n" OR EXISTS "${pack}")
    message(FATAL_ERROR "Expected a UTF-8 plan without a Pack")
endif()
check_row("${legacy}" 1 0 1 legacy "" "Images/Legacy.dds")
check_row("${texture}" 1 0 0 unused "${unused},${material}" "Images/色.dds")
check_row("${model}" 3 0 0 unused "${child}" "Marker.cuemodel")

file(WRITE "${manifest}" "formatVersion=1\nasset.${parent}=9\nasset.${automatic}=2\n"
    "asset.${audio}=8\nasset.${legacy}=1")
run_cook("${plan}" ok -PlanOnly)
file(READ "${plan}" rows)
check_row("${sceneId}" 4 0 1 automatic "" "Boot.cuescene")
check_row("${automatic}" 2 1 1 automatic "${sceneId}" "Auto.cuemat")
check_row("${legacy}" 1 1 1 legacy "" "Images/Legacy.dds")
check_row("${parent}" 9 1 1 explicit "" "Parent.cuefx")
check_row("${child}" 9 0 1 dependency "${parent}" "Child.cuefx")
check_row("${model}" 3 0 1 dependency "${child}" "Marker.cuemodel")
check_row("${material}" 2 0 1 dependency "${model}" "${material}.cuemat")
check_row("${texture}" 1 0 1 dependency "${unused},${material}" "Images/色.dds")
check_row("${audio}" 8 1 1 explicit "" "Clip.wav")
check_row("${unused}" 2 0 0 unused "" "${unused}.cuemat")
run_cook("${pack}" ok)
file(READ "${pack}" header LIMIT 16 HEX)
if(NOT header STREQUAL "4355455041434b370900000005000000")
    message(FATAL_ERROR "Expected CUEPACK7 with nine entries and five direct dependencies: ${header}")
endif()
set(offset 16)
foreach(id IN ITEMS ${sceneId} ${texture} ${legacy} ${model} ${material} ${automatic} ${audio} ${child} ${parent})
    # Binary の改行変換を避けて ID の 36 バイトをそのまま比較する
    file(READ "${pack}" packedId OFFSET ${offset} LIMIT 36 HEX)
    string(HEX "${id}" expectedId)
    if(NOT packedId STREQUAL expectedId)
        message(FATAL_ERROR "Unexpected asset at ${offset}: ${packedId} (expected ${id})")
    endif()
    math(EXPR offset "${offset} + 72")
endforeach()
file(READ "${pack}" links OFFSET ${offset} LIMIT 20 HEX)
if(NOT links STREQUAL "0500000004000000010000000300000007000000")
    message(FATAL_ERROR "Manual selections changed the direct dependency index: ${links}")
endif()
# 差分の基準は最後に正常生成した Pack。無変更と 1 枚だけ変更した場合を比較する
set(indexReport "${CUE_FIXTURE_ROOT}/Tools/AssetCookReport.tsv")
run_cook("${pack}" ok)
file(READ "${indexReport}" delta)
if(NOT delta MATCHES "^unchanged\t")
    message(FATAL_ERROR "Expected unchanged Pack: ${delta}")
endif()
file(WRITE "${CUE_FIXTURE_ROOT}/ChangePixel.ps1" [=[
$file = Join-Path $PSScriptRoot 'Content/Images/色.dds'
$bytes = [IO.File]::ReadAllBytes($file)
$bytes[-1] = $bytes[-1] -bxor 1
[IO.File]::WriteAllBytes($file, $bytes)
]=])
execute_process(COMMAND pwsh -NoProfile -File "${CUE_FIXTURE_ROOT}/ChangePixel.ps1" COMMAND_ERROR_IS_FATAL ANY)
run_cook("${pack}" ok)
file(READ "${indexReport}" delta)
if(NOT delta MATCHES "${texture}\tsource" OR delta MATCHES "${legacy}" OR delta MATCHES "${audio}")
    message(FATAL_ERROR "Unrelated assets invalidated: ${delta}")
endif()
foreach(id IN ITEMS ${material} ${model} ${child} ${parent})
    if(NOT delta MATCHES "${id}\tdependency")
        message(FATAL_ERROR "Missing reverse dependency ${id}: ${delta}")
    endif()
endforeach()
file(SHA256 "${pack}" previous)
# 新規キャッシュでの Cook と、依存索引を使った Cook のバイト列も比較する
set(clean "${CUE_FIXTURE_ROOT}/clean.cuepak")
execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
    -ContentRoot "${content}" -StartupScene "${startup}" -ToolCache "${CUE_FIXTURE_ROOT}/CleanTools"
    -AssetCooker "${CUE_ASSET_COOKER}" -OutputFile "${clean}" -PackStartupScene COMMAND_ERROR_IS_FATAL ANY)
file(SHA256 "${clean}" cleanHash)
if(NOT previous STREQUAL cleanHash)
    message(FATAL_ERROR "Incremental and clean Cook differ")
endif()

# 別の指定で再計算する。利用元が未収録なら手動収録、収録済みなら解除後も残る依存になる
file(WRITE "${manifest}" "formatVersion=1\nasset.${model}=3\nasset.${texture}=1\nasset.${unused}=2\n")
run_cook("${plan}" ok -PlanOnly)
file(READ "${plan}" rows)
check_row("${model}" 3 1 1 explicit "${child}" "Marker.cuemodel")
check_row("${unused}" 2 1 1 explicit "" "${unused}.cuemat")
check_row("${texture}" 1 1 1 dependency "${unused},${material}" "Images/色.dds")
check_row("${child}" 9 0 0 unused "${parent}" "Child.cuefx")

# Script の EffectRef は起動時の直接依存にせず、間接参照を含めて製品に収録する
file(READ "${startup}" savedScene)
set(instance "script.5213136d-79d2-42dd-9c77-d9f8da57f5e5")
file(APPEND "${startup}" "${instance}.typeId=example.Burst\n${instance}.schemaVersion=1\n"
    "${instance}.enabled=true\n${instance}.property.burst=asset:${parent}\n")
run_cook("${plan}" ok -PlanOnly)
file(READ "${plan}" rows)
check_row("${parent}" 9 0 1 automatic "${sceneId}" "Parent.cuefx")
check_row("${child}" 9 0 1 dependency "${parent}" "Child.cuefx")
run_cook("${CUE_FIXTURE_ROOT}/Script/Assets.cuepak" ok)
file(WRITE "${startup}" "${savedScene}")

# 一覧は解除可能な行を返す。型違いの ID が別ルートから必要な場合も診断を失わない
file(WRITE "${manifest}" "formatVersion=1\nasset.${parent}=9\nasset.${material}=3\nasset.${missing}=8\n")
run_cook("${plan}" ok -PlanOnly)
file(READ "${plan}" rows)
check_row("${material}" 3 1 0 mismatch "${model}" "")
check_row("${missing}" 8 1 0 missing "" "")
run_cook("${pack}" mismatch)
file(WRITE "${manifest}" "formatVersion=1\nasset.${missing}=8\n")
run_cook("${pack}" missing)
file(WRITE "${manifest}" "formatVersion=1\nasset.${model}=3\nasset.${model}=3\n")
run_cook("${pack}" duplicate)
file(WRITE "${manifest}" "formatVersion=1\nasset.${sceneId}=4\n")
run_cook("${pack}" "Invalid PackageAssets")
file(SHA256 "${pack}" after)
if(NOT previous STREQUAL after)
    message(FATAL_ERROR "An invalid package selection replaced the previously published Pack")
endif()

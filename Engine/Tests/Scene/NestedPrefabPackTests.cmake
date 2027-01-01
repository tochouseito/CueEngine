# 保存済みの編隊と敵には古い武器だけがある。末端の原本変更を中間ファイルの再保存なしで検出する
set(source "${CUE_FIXTURE_ROOT}/Source")
set(pack "${CUE_FIXTURE_ROOT}/Content/Assets.cuepak")
file(MAKE_DIRECTORY "${source}" "${CUE_FIXTURE_ROOT}/Content")
set(prefix "34000000-0000-4000-8000-0000000000")
set(weapon "${prefix}01")
set(enemy "${prefix}02")
set(group "${prefix}03")
set(variant "${prefix}06")
file(WRITE "${CUE_FIXTURE_ROOT}/Startup.cuescene"
    "formatVersion=1\nsceneId=${prefix}04\nname=Stage\n\n[object ${prefix}05]\nname=Spawn\n")

# 比較元は直下の原本の展開値。さらに内側の配置情報は含めない
function(write_part file asset child object child_object placement)
    set(base "prefabVersion=3\\nprefabId=${child}\\nname=Part\\n\\n[object ${child_object}]\\nname=Original\\n")
    file(WRITE "${source}/${file}.cueprefab"
        "prefabVersion=21\nprefabId=${asset}\nname=Part\nprefab.baseline=${placement}|${base}\n"
        "\n[object ${object}]\nname=Original\nprefab.sourceId=${child}\n"
        "prefab.link=${placement}|${child}|${child_object}|transform\n")
endfunction()
write_part(Enemy "${enemy}" "${weapon}" "${prefix}12" "${prefix}11" "${prefix}22")
write_part(Group "${group}" "${enemy}" "${prefix}13" "${prefix}12" "${prefix}23")
file(APPEND "${source}/Group.cueprefab" "transform.position=4,0,0\ntransform.rotation=0,0,0,1\ntransform.scale=1,1,1\n")

# 派生型は古い原本から名前だけを変更した。原本の新しい姿勢と武器の子も取り込む
function(write_variant base)
    set(old "prefabVersion=3\\nprefabId=${base}\\nname=Part\\n\\n[object ${prefix}13]\\nname=Original\\n")
    file(WRITE "${source}/Elite.cueprefab"
        "prefabVersion=22\nprefabId=${variant}\nname=Elite\nprefab.base=${prefix}24\n"
        "prefab.baseline=${prefix}24|${old}\n\n[object ${prefix}17]\nname=Elite\n"
        "prefab.sourceId=${base}\nprefab.link=${prefix}24|${base}|${prefix}13|transform\n")
endfunction()
write_variant("${group}")
set(original "prefabVersion=3\nprefabId=${weapon}\nname=Part\n\n[object ${prefix}11]\nname=Improved\n")
string(APPEND original "\n[object ${prefix}14]\nname=Sight\nparent=${prefix}11\n")
file(WRITE "${source}/Weapon.cueprefab" "${original}")

function(cook expected)
    execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
        -AssetCooker "${CUE_ASSET_COOKER}" -ContentRoot "${source}" -OutputFile "${pack}"
        -StartupScene "${CUE_FIXTURE_ROOT}/Startup.cuescene" -ToolCache "${CUE_FIXTURE_ROOT}/Tools" -PackStartupScene
        RESULT_VARIABLE code OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(expected STREQUAL "ok")
        if(NOT code EQUAL 0)
            message(FATAL_ERROR "Nested cook failed ${output} ${error}")
        endif()
        execute_process(COMMAND "${CUE_TEST_EXE}" --nested "${CUE_FIXTURE_ROOT}" COMMAND_ERROR_IS_FATAL ANY)
    else()
        file(SHA256 "${pack}" actual)
        if(code EQUAL 0 OR NOT "${output}${error}" MATCHES "${expected}" OR NOT actual STREQUAL valid)
            message(FATAL_ERROR "Expected ${expected}, unchanged pack. ${output} ${error}")
        endif()
    endif()
endfunction()

cook(ok)
file(SHA256 "${pack}" valid)

# Pack 内では展開済みでも、制作時の一覧では直下の参照元を確認できる
set(plan "${CUE_FIXTURE_ROOT}/Plan.txt")
execute_process(COMMAND pwsh -NoProfile -NonInteractive -File "${CUE_SOURCE_ROOT}/cmake/CookGameAssets.ps1"
    -AssetCooker "${CUE_ASSET_COOKER}" -ContentRoot "${source}" -OutputFile "${plan}"
    -StartupScene "${CUE_FIXTURE_ROOT}/Startup.cuescene" -ToolCache "${CUE_FIXTURE_ROOT}/Tools" -PackStartupScene -PlanOnly
    COMMAND_ERROR_IS_FATAL ANY)
file(READ "${plan}" entries)
if(NOT entries MATCHES "${weapon}\t6\t[^\n]*\t${enemy}\tWeapon.cueprefab" OR
   NOT entries MATCHES "${group}\t6\t[^\n]*\t${variant}\tGroup.cueprefab" OR
   NOT entries MATCHES "${enemy}\t6\t[^\n]*\t${group}\tEnemy.cueprefab")
    message(FATAL_ERROR "Missing direct Prefab dependencies in ${entries}")
endif()
write_variant("${variant}")
cook("Prefab.nested.cycle")
write_variant("${prefix}98")
cook("Prefab.nested.missing")
write_variant("${group}")
write_part(Weapon "${weapon}" "${variant}" "${prefix}11" "${prefix}17" "${prefix}21")
cook("Prefab.nested.cycle")
write_part(Weapon "${weapon}" "${weapon}" "${prefix}11" "${prefix}15" "${prefix}21")
cook("Prefab.nested.cycle")
write_part(Weapon "${weapon}" "${group}" "${prefix}11" "${prefix}13" "${prefix}21")
cook("Prefab.nested.cycle")
write_part(Weapon "${weapon}" "${prefix}99" "${prefix}11" "${prefix}16" "${prefix}21")
cook("Prefab.nested.missing")
file(WRITE "${source}/Weapon.cueprefab" "${original}")
cook(ok)

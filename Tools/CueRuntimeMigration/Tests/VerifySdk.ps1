#requires -Version 7.4
param(
    [string]$RuntimeCheckout
)
$ErrorActionPreference = 'Stop'
$engine = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../../..'))
$root = Join-Path $engine ('out/rt-sdk-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
$game = Join-Path $root 'Game'
$sdk = Join-Path $root 'Sdk'

# 共通の移行経路から Source・Scene・登録表を組み立てる。入力や過去の結果は変更しない
New-Item -Path $root -ItemType Directory -ErrorAction Stop | Out-Null
Write-Output "Fixture $root"
& (Join-Path $PSScriptRoot '../Migrate.ps1') -Project (Join-Path $PSScriptRoot 'Fixtures/Legacy/Samples/RotateCube/RotateCube.cueproj') `
    -Destination $game -Backup (Join-Path $root 'Backup') | Out-Null
Copy-Item -LiteralPath (Join-Path $engine 'Templates/GameWorkspace/CMakeLists.txt') -Destination $game

# 配布処理が複写するうち Script のビルドに必要な Source だけで、開発 Checkout に依存しないことを確認する
New-Item -Path "$sdk/Engine/Source" -ItemType Directory -Force | Out-Null
Copy-Item -LiteralPath "$engine/cmake" -Destination $sdk -Recurse
Copy-Item -LiteralPath "$engine/Engine/Version.json" -Destination "$sdk/Engine"
foreach ($module in 'CueRuntime', 'Foundation', 'Math', 'ScriptData', 'Script') {
    Copy-Item -LiteralPath "$engine/Engine/Source/$module" -Destination "$sdk/Engine/Source" -Recurse
}
Set-Content -LiteralPath "$sdk/engine.cueengine" -Value 'buildId=cue-runtime-sdk-test' -Encoding utf8NoBOM
$arguments = @('-G', 'Visual Studio 18 2026', '-A', 'x64', '-DCMAKE_CONFIGURATION_TYPES=Debug;Development;Release',
    '-DCUE_GAME_PLATFORM=Windows', '-DCUE_GAME_ARCHITECTURE=x64')

# 方式未指定と明示した旧 C++ は、開発版と配布版の両方で Source の読込より前に診断する
$old = Join-Path $root 'Old'
& "$PSScriptRoot/../Restore.ps1" -Backup "$root/Backup" -Destination $old | Out-Null
Copy-Item -LiteralPath "$engine/Templates/GameWorkspace/CMakeLists.txt" -Destination $old
foreach ($mode in 'Unspecified', 'Native') {
    if ($mode -eq 'Native') {
        [IO.File]::AppendAllText("$old/RotateCube.cueproj", "`nscriptMode=native-cpp`n")
    }
    foreach ($source in $engine, $sdk) {
        $name = if ($source -eq $engine) { 'Local' } else { 'Packaged' }
        $build = "$root/$name-$mode"
        & cmake -S $old -B $build @arguments "-DCUE_ENGINE_ROOT=$source" *> "$build.log"
        if ($LASTEXITCODE -eq 0 -or !(Select-String -Path "$build.log" -SimpleMatch 'CueRuntime migration required')) {
            throw "$name SDK accepted or misdiagnosed the old mode: $mode"
        }
    }
}
if ($RuntimeCheckout) {
    $runtime = (Resolve-Path -LiteralPath $RuntimeCheckout).Path
    # 同梱版を選んだ SDK では、別 Checkout からの置き換えを拒否する
    & cmake -S $game -B "$root/Rejected" @arguments "-DCUE_ENGINE_ROOT=$sdk" "-DCUE_RUNTIME_SOURCE_DIR=$runtime" *> "$root/Rejected.log"
    if ($LASTEXITCODE -eq 0 -or !(Select-String -Path "$root/Rejected.log" -SimpleMatch 'CueRuntime override requires')) {
        throw 'Unexpected SDK override result'
    }
}
foreach ($mode in 'Local', 'Installed') {
    $build = Join-Path $root $mode
    $selected = if ($mode -eq 'Local') { $engine } else { $sdk }
    $options = @("-DCUE_ENGINE_ROOT=$selected")
    if ($mode -eq 'Local' -and $RuntimeCheckout) {
        $options += "-DCUE_RUNTIME_SOURCE_DIR=$runtime"
    }
    & cmake -S $game -B $build @arguments @options *> "$root/$mode-config.log"
    if ($LASTEXITCODE) {
        Get-Content "$root/$mode-config.log" -Tail 20
        throw "$mode SDK configure failed"
    }
    & cmake --build $build --config Development --target Cue.GameProjectBuild --parallel 2 *> "$root/$mode-build.log"
    if ($LASTEXITCODE) {
        Get-Content "$root/$mode-build.log" -Tail 18
        throw "$mode SDK build failed"
    }
    $moduleRoot = Join-Path $game 'Build/Windows/x64/Development'
    foreach ($file in 'Runtime/RotateCubeGame.dll', 'Libraries/RotateCubeGameStatic.lib') {
        if (!(Test-Path -LiteralPath (Join-Path $moduleRoot $file) -PathType Leaf)) {
            throw "Missing $file"
        }
    }
    # 両方の成果物を分けて保持し、同じ Probe と Scene で後から比較できるようにする
    Copy-Item -LiteralPath "$moduleRoot/Runtime/RotateCubeGame.dll" -Destination "$root/$mode/RotateCubeGame.dll"
    Copy-Item -LiteralPath "$moduleRoot/Libraries/RotateCubeGameStatic.lib" -Destination "$root/$mode/RotateCubeGameStatic.lib"
    Write-Output "$mode SDK passed"
}

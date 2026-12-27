#requires -Version 7.4
param(
    [Parameter(Mandatory)][string]$Probe,
    [Parameter(Mandatory)][string]$Capture,
    [Parameter(Mandatory)][string]$Export,
    [Parameter(Mandatory)][string]$Output,
    [Parameter(Mandatory)][string]$LegacyEngineRoot,
    [switch]$RuntimeFirst
)
. (Join-Path $PSScriptRoot '../Common.ps1')
. (Join-Path $PSScriptRoot 'ScriptAbi.ps1')
$engine = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../../..'))
$root = Resolve-NewDirectory $Output
$probePath = Resolve-RealPath $Probe
$capturePath = Resolve-RealPath $Capture
$exportPath = Resolve-RealPath $Export
New-Item -ItemType Directory -Path $root -ErrorAction Stop | Out-Null

# 同じ Scene を持つ復旧版と移行版を別々に構成する。入力プロジェクトは両方とも読み取り専用
& "$PSScriptRoot/../Migrate.ps1" -Project "$PSScriptRoot/Fixtures/Legacy/Samples/RotateCube/RotateCube.cueproj" -Backup "$root/Backup" -Destination "$root/Runtime" | Out-Null
& "$PSScriptRoot/../Restore.ps1" -Backup "$root/Backup" -Destination "$root/Native" | Out-Null
$settings = @('-G', 'Visual Studio 18 2026', '-A', 'x64',
    '-DCMAKE_CONFIGURATION_TYPES=Debug;Development;Release', '-DCUE_GAME_PLATFORM=Windows', '-DCUE_GAME_ARCHITECTURE=x64')
$metrics = @()
$versions = @{}
$modes = if ($RuntimeFirst) { 'Runtime', 'Native' } else { 'Native', 'Runtime' }
foreach ($mode in $modes) {
    $game = "$root/$mode"
    $build = "$root/$mode-build"
    # 比較元の DLL は旧方式をサポートする SDK でのみビルドする
    $sdk = if ($mode -eq 'Native') { Resolve-RealPath $LegacyEngineRoot } else { $engine }
    $versions[$mode] = Get-CueSdkScriptAbi $sdk
    Copy-Item -LiteralPath "$sdk/Templates/GameWorkspace/CMakeLists.txt" -Destination $game
    & cmake -S $game -B $build @settings "-DCUE_ENGINE_ROOT=$sdk" *> "$root/$mode-config.log"
    if ($LASTEXITCODE) {
        throw "Configuration failed: $mode"
    }
    # 構成時間は含めず、変換、SDK、DLL、Static ライブラリを初めてビルドする実時間を記録する
    $clock = [Diagnostics.Stopwatch]::StartNew()
    & cmake --build $build --config Development --target Cue.GameProjectBuild --parallel 3 *> "$root/$mode-build.log"
    $clock.Stop()
    if ($LASTEXITCODE) {
        throw "Compilation failed: $mode"
    }
    $metrics += [pscustomobject]@{ Mode=$mode; BuildSeconds=$clock.Elapsed.TotalSeconds; ScriptAbi=$versions[$mode] }
    Write-Output "$mode build $($clock.Elapsed.TotalSeconds) s"
}
$metrics | Export-Csv -LiteralPath "$root/build.csv"
$hashes = $null
$results = @()
foreach ($mode in $modes) {
    $game = "$root/$mode"
    $outputDir = "$root/$mode-tracy"
    $module = "$game/Build/Windows/x64/Development/Runtime/RotateCubeGame.dll"
    $parameters = @('--probe', $probePath, '--module', $module, '--scene', "$game/Content/Scenes/RotateCube.cuescene",
                    '--capture', $capturePath, '--export', $exportPath, '--output', $outputDir)
    & python -B "$engine/Engine/Tests/Performance/MeasureNativeScriptCpu.py" @parameters
    if ($LASTEXITCODE) {
        throw "Capture failed: $mode"
    }
    $manifest = Get-Content "$outputDir/manifest.json" -Raw | ConvertFrom-Json
    $currentHashes = $manifest.generated_scene_sha256 | ConvertTo-Json -Compress
    if ($hashes -and $hashes -cne $currentHashes) {
        throw 'Comparison rejected: generated scene mismatch'
    }
    $hashes = $currentHashes
    $samples = Import-Csv "$outputDir/summary.csv"
    foreach ($row in $samples) {
        if ($row.zone -ne 'ScriptSystem.Update' -or $row.run -ne 'pooled') {
            continue
        }
        # 3 試行のプロセス全体のピークの中央値。ゲーム専用ヒープのサイズとして解釈しない
        $peaks = foreach ($run in 1..3) {
            $log = [IO.File]::ReadAllText("$outputDir/scripts-$($row.scripts)-run-$run/probe.log")
            if ($log -cnotmatch '(?m)^script_abi=(\d+)\r?$' -or [uint32]$Matches[1] -ne $versions[$mode]) {
                throw "Unexpected Script ABI for $mode (expected $($versions[$mode])). Check SDK and rebuild CueNativeScriptTimingProbe"
            }
            if ($log -notmatch '(?m)^peak_working_set_bytes=(\d+)') {
                throw 'Rebuild CueNativeScriptTimingProbe for the memory measurement'
            }
            [long]$Matches[1]
        }
        $results += [pscustomobject]@{ Mode=$mode; Scripts=$row.scripts; MedianNs=$row.p50_ns;
            P95Ns=$row.p95_ns; PeakWorkingSetBytes=($peaks | Sort-Object)[1] }
    }
}
$results | Export-Csv -LiteralPath "$root/compare.csv"
$results | Format-Table

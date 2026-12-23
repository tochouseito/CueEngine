param(
    [Parameter(Mandatory)][ValidateSet('Actors', 'Rig', 'RigNoIK')][string]$Mode,
    [ValidateSet('Debug', 'Development', 'Release')][string]$Configuration = 'Debug',
    [string]$VcpkgRoot = $env:VCPKG_ROOT,
    [string]$FixtureParent
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$editor = Join-Path $root "out/build/windows-vs2026/bin/$Configuration/CueRotateCubeIntegrationTests.exe"
if (!$FixtureParent) { $FixtureParent = Join-Path $root 'out' }
if (!$VcpkgRoot) { throw 'VCPKG_ROOT または -VcpkgRoot を指定してください' }
$toolchain = (Resolve-Path (Join-Path $VcpkgRoot 'scripts/buildsystems/vcpkg.cmake')).Path
$cmake = (Get-Command cmake -CommandType Application | Select-Object -First 1).Source
$folder = if ($Mode -eq 'Actors') { 'Actors' } else { 'Rig' }
$source = (Resolve-Path (Join-Path $PSScriptRoot "Fixtures/$folder")).Path
$project = if ($Mode -eq 'Actors') { 'Locomotion.cueproj' } else { 'RotateCubeTest.cueproj' }
$option = if ($Mode -eq 'Actors') { '--animation' } else { '--rig' }
$variable = if ($Mode -eq 'Actors') { 'CUE_ANIMATION_OBSERVATION' } else { 'CUE_RIG_OBSERVATION' }

# 検証用 Scene と設定を複製し、追跡中のプロジェクトに生成物や実行ログを書き込まない
$parent = [IO.Directory]::CreateDirectory($FixtureParent).FullName
$copy = Join-Path $parent ('a' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $copy -ErrorAction Stop | Out-Null
foreach ($entry in $project, 'Content', 'Source')
{
    Copy-Item -LiteralPath (Join-Path $source $entry) -Destination $copy -Recurse
}
Copy-Item -LiteralPath (Join-Path $root 'Templates/GameWorkspace/CMakeLists.txt') -Destination $copy
if ($Mode -eq 'RigNoIK')
{
    # Root Motion と物理は保持し、両者の足首の指定だけを検証用コピーから外す
    $option = '--rig-no-ik'
    $scene = Join-Path $copy 'Content/Scenes/Rig.cuescene'
    $text = [IO.File]::ReadAllText($scene)
    if ([regex]::Matches($text, '@1,4,7,').Count -ne 2) { throw '検証用の両足の指定が見つかりません' }
    [IO.File]::WriteAllText($scene, $text.Replace('@1,4,7,', '@1,-1,-1,'))
}

# PlayHost の通知と Editor が受け取る描画スナップショットの両方を照合する
$log = Join-Path $copy 'play.txt'
$previous = [Environment]::GetEnvironmentVariable($variable, 'Process')
try
{
    [Environment]::SetEnvironmentVariable($variable, $log, 'Process')
    Write-Output "検証用プロジェクト $copy"
    & $editor (Join-Path $copy $project) $root $cmake $toolchain $VcpkgRoot $option
    if ($LASTEXITCODE -ne 0) { throw "Animation Play failed ($LASTEXITCODE)" }
    $observations = @(Get-Content -LiteralPath $log)
    if ($Mode -eq 'Actors')
    {
        $expected = @('event 1 11 45', 'event 3 33 96', 'event 1 11 105', 'event 1 11 165', 'finished 271')
        if (($observations -join '|') -ne ($expected -join '|')) { throw 'アニメーション通知が想定と異なります' }
    }
    else
    {
        $end = @($observations | Where-Object { $_ -match '^(400|410|420|430|440|450) ' })
        if ($end.Count -ne 6) { throw '壁への到着後の記録が不足しています' }
        foreach ($entry in $end)
        {
            $tick, $first, $second = $entry -split ' '
            if ([double]$first -le 1.05 -or [double]$first -ge 1.13 -or
                [double]$second -le 1.05 -or [double]$second -ge 1.13)
            {
                throw "Tick $tick で壁との衝突位置が想定と異なります"
            }
        }
    }
    Write-Output "アニメーションの検証に成功しました $log"
}
finally
{
    [Environment]::SetEnvironmentVariable($variable, $previous, 'Process')
}

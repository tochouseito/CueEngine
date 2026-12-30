# 実際の CTest で試験の分担と、実行漏れ・意図しない Skip の拒否を確認する
$ErrorActionPreference = 'Stop'
$runner = Join-Path $PSScriptRoot 'Invoke-ReleaseTests.ps1'
$root = Join-Path $PSScriptRoot ('../../../out/release-plan-tests/' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($root)
$definition = Join-Path $root 'CTestTestfile.cmake'
$pwsh = (Get-Process -Id $PID).Path.Replace('\', '/')
$tests = @('Cue.NewModule', 'Cue.Audio.Endpoints', 'Cue.Renderer.DX12.FilterViews', 'Cue.Renderer.DX12.SceneRenderer',
    'Cue.Renderer.DX12.FilterModern', 'Cue.Renderer.DX12.FilterMesh', 'Cue.Editor.ProjectSwitch',
    'Cue.Editor.MemoryPlay', 'Cue.Editor.EmbeddedPlay', 'Cue.Renderer.DX12.GameUiResolution',
    'Cue.Assets.PackagePlan', 'Cue.Scene.PrefabPack', 'Cue.Editor.GameBuild',
    'Cue.Renderer.DX12.FilterMeshExtra', 'Cue.Assets.PackagePlanExtra', 'Cue.Scene.Prefab',
    'Cue.Assets.MaterialGraph', 'Cue.Assets.MaterialGraph.Dxc', 'Cue.Project.GameAppCMake', 'Cue.Script.Play',
    'Cue.RotateCube.Sample', 'Cue.RotateCube.CueRuntime',
    'Cue.RotateCube.CueRuntimeAuthoring', 'Cue.RotateCube.CueRuntimeTables')
$trace = Join-Path $root 'trace.txt'
@(
    '[0 ms] SceneRenderer test=18 frame=0 preparing initial graph, shaders and pipelines'
    '[70 ms] SceneRenderer test=18 frame=0 initial graph ready'
    'CueTestPhase InitialGraph.DXC 0 ms'
    'CueTestPhase InitialGraph.PSO 12 ms'
    '[80 ms] SceneRenderer test=18 frame=0 record and submit'
    '[100 ms] SceneRenderer test=18 frame=0 wait for completion'
    '[103 ms] SceneRenderer test=18 frame=0 completed'
    ('noisy output ' + 'x' * 2048)
    '[105 ms] SceneRenderer test=18 frame=1 record and submit'
    '[111 ms] SceneRenderer test=18 frame=1 wait for completion'
    '[115 ms] SceneRenderer test=18 frame=1 completed'
) | Set-Content -LiteralPath $trace -Encoding utf8NoBOM
@(
    'ProjectSwitch DXIL hits=120 compiles=30 PSO misses=150'
    'CueTestPhase ProjectSwitch.DXC 7125 ms'
) | Set-Content -LiteralPath "$root/switch.txt" -Encoding utf8NoBOM
@(
    'LiveEditor DXIL hits=94 compiles=0 PSO misses=108'
    'CueTestPhase LiveEditor.Initialize 2145 ms'
    'CueTestPhase LiveEditor.FirstRender 13180 ms'
    'CueTestPhase LiveEditor.Describe 13180 ms'
    'CueTestPhase LiveEdit.FirstView 335 ms'
) | Set-Content -LiteralPath "$root/live.txt" -Encoding utf8NoBOM
@(
    'RecoveryEditor DXIL hits=94 compiles=0 PSO misses=108'
    'CueTestPhase RecoveryEditor.DXC 0 ms'
    'CueTestPhase HangRecovery.Recovery 1510 ms'
) | Set-Content -LiteralPath "$root/recovery.txt" -Encoding utf8NoBOM
$fixture = @($tests | ForEach-Object {
    if ($_ -eq 'Cue.Audio.Endpoints')
    {
        "add_test($_ `"$pwsh`" -NoProfile -Command `"exit 77`")"
        "set_tests_properties($_ PROPERTIES SKIP_RETURN_CODE 77)"
    }
    elseif ($_ -eq 'Cue.Renderer.DX12.FilterViews') { "add_test($_ cmake -E cat trace.txt)" }
    elseif ($_ -eq 'Cue.Editor.ProjectSwitch') { "add_test($_ cmake -E cat switch.txt)" }
    elseif ($_ -eq 'Cue.Editor.MemoryPlay') { "add_test($_ cmake -E cat live.txt)" }
    elseif ($_ -eq 'Cue.Editor.EmbeddedPlay') { "add_test($_ cmake -E cat live.txt recovery.txt)" }
    elseif ($_ -eq 'Cue.Project.GameAppCMake') { "add_test($_ cmake -E echo `"-- CueTestPhase InitialBuild 1520 ms`")" }
    else { "add_test($_ cmake -E true)" }
})
$fixture += 'set_tests_properties(Cue.Assets.MaterialGraph PROPERTIES FIXTURES_SETUP Graph)'
$fixture += 'set_tests_properties(Cue.Assets.MaterialGraph.Dxc PROPERTIES FIXTURES_REQUIRED Graph)'
$fixture | Set-Content -LiteralPath $definition -Encoding utf8NoBOM
$previousOutput = $env:GITHUB_OUTPUT
try
{
    # 公開 Job と同じ出力を読み、SDK を待つ組が通常の回帰試験へ混入しないことを確認する
    $env:GITHUB_OUTPUT = Join-Path $root 'outputs.txt'
    $plan = & $runner -BuildDirectory $root -Plan
    $outputs = Get-Content -LiteralPath $env:GITHUB_OUTPUT -Raw | ConvertFrom-StringData
}
finally { $env:GITHUB_OUTPUT = $previousOutput }
$regression = @($outputs.regression | ConvertFrom-Json)
$rotateCube = @($outputs.rotatecube | ConvertFrom-Json)
if ($outputs.suite -cne $plan.Suite -or $regression.Count -ne 4 -or $rotateCube.Count -ne 4 -or
    ($regression -cnotlike 'regression-*') -or ($rotateCube -clike 'regression-*') -or
    (Compare-Object $plan.Groups ($regression + $rotateCube) -CaseSensitive))
{
    throw 'Incomplete or overlapping release test matrices'
}
if ($plan.Groups.Count -ne 8 -or $plan.Total -ne $tests.Count) { throw 'Unexpected partition size' }
if ($plan.Assignments['Cue.NewModule'] -cne 'regression-editor' -or
    $plan.Assignments['Cue.Editor.ProjectSwitch'] -cne 'regression-editor' -or
    $plan.Assignments['Cue.Editor.MemoryPlay'] -cne 'regression-editor' -or
    $plan.Assignments['Cue.Editor.EmbeddedPlay'] -cne 'regression-editor' -or
    $plan.Assignments['Cue.Scene.Prefab'] -cne 'regression-editor' -or
    $plan.Assignments['Cue.Renderer.DX12.FilterMesh'] -cne 'regression-editor' -or
    $plan.Assignments['Cue.Renderer.DX12.FilterMeshExtra'] -cne 'regression-views' -or
    $plan.Assignments['Cue.Renderer.DX12.FilterModern'] -cne 'regression-views' -or
    $plan.Assignments['Cue.Renderer.DX12.FilterViews'] -cne 'regression-views' -or
    $plan.Assignments['Cue.Renderer.DX12.GameUiResolution'] -cne 'regression-views' -or
    $plan.Assignments['Cue.Renderer.DX12.SceneRenderer'] -cne 'regression-renderer' -or
    $plan.Assignments['Cue.Assets.MaterialGraph.Dxc'] -cne 'regression-renderer' -or
    $plan.Assignments['Cue.Assets.PackagePlanExtra'] -cne 'regression-renderer' -or
    $plan.Assignments['Cue.Assets.PackagePlan'] -cne 'regression-build' -or
    $plan.Assignments['Cue.Scene.PrefabPack'] -cne 'regression-build' -or
    $plan.Assignments['Cue.Editor.GameBuild'] -cne 'regression-build' -or
    $plan.Assignments['Cue.Project.GameAppCMake'] -cne 'regression-build' -or
    $plan.Assignments['Cue.Script.Play'] -cne 'regression-build') { throw 'Unexpected regression assignment' }
foreach ($group in ($regression + $rotateCube))
{
    & $runner -BuildDirectory $root -Group $group -ExpectedSuite $plan.Suite
}
$actual = @(Get-ChildItem -LiteralPath $root -Filter 'release-*.txt' | Get-Content)
if (Compare-Object $tests $actual -CaseSensitive) { throw 'Duplicate or missing CTest selection' }

$job = [pscustomobject]@{
    name = 'test (regression-views)'
    run_attempt = 2
    conclusion = 'success'
    started_at = '2026-12-01T00:00:00Z'
    completed_at = '2026-12-01T00:00:30Z'
    steps = @([pscustomobject]@{
        name = 'Test'
        number = 1
        conclusion = 'success'
        started_at = '2026-12-01T00:00:05Z'
        completed_at = '2026-12-01T00:00:23Z'
    })
}
$report = Join-Path $root 'report'
# 英語 Runner と日本語の開発 PC の両方で、階層と呼出時間だけを抽出する
$buildRoot = Join-Path $root 'release-timings/debug'
[void][IO.Directory]::CreateDirectory($buildRoot)
$buildLog = Join-Path $root 'msbuild.log'
@(
    'private build command'
    'Id                 : Exclusive Time   Total Time   Path (Targets)'
    '0                  : 1.250s           4.500s       C:\private source\CueAllTests.vcxproj ()'
    '| 1                : 2.000s           2.000s       C:\private source\Cue.Head.vcxproj ()'
    '| . 2              : 0.001s           0.001s       C:\private source\Cue.Head.vcxproj (GetTargetPath)'
    ''
    'Project Evaluation Performance Summary:'
    '     250 ms  C:\private source\Cue.Head.vcxproj   1 calls'
    ''
    'Project Performance Summary:'
    '    2500 ms  C:\private source\Cue.Head.vcxproj   2 calls'
    '        1 ms  GetTargetPath                        1 calls'
    ''
    'Target Performance Summary:'
    '    1234 ms  ClCompile             2 calls'
    '     500 ms  Link                  1 calls'
    ''
    'Task Performance Summary:'
    '     400 ms  Link                  1 calls'
    ''
    '     400 ms  Ignored               1 calls'
) | Set-Content -LiteralPath $buildLog
& "$PSScriptRoot/Export-MSBuildTimings.ps1" -Log $buildLog -Destination "$buildRoot/debug-msbuild.csv"
@(
    'ID : 排他時間   合計時間   パス (ターゲット)'
    '0  : 0.025 秒   0.050 秒   C:\private source\Cue.Math.vcxproj ()'
    ''
    'プロジェクト評価パフォーマンスの概要:'
    '      2 ミリ秒  C:\private source\Cue.Math.vcxproj   1 回呼び出し'
    ''
    'プロジェクト パフォーマンスの概要:'
    '     60 ミリ秒  C:\private source\Cue.Math.vcxproj   2 回呼び出し'
    ''
    'ターゲット パフォーマンスの概要:'
    '     10 ミリ秒  ResolveProjectReferences            2 回呼び出し'
    ''
    'タスク パフォーマンスの概要:'
    '      9 ミリ秒  MSBuild                             2 回呼び出し'
) | Set-Content -LiteralPath $buildLog
& "$PSScriptRoot/Export-MSBuildTimings.ps1" -Log $buildLog -Destination "$root/japanese.csv"
$japanese = @(Import-Csv "$root/japanese.csv")
if ($japanese.Count -ne 5 -or $japanese[0].ExclusiveSeconds -ne '0.025' -or $japanese[2].Kind -ne 'Project' -or
    $japanese[3].Calls -ne '2' -or $japanese[4].Seconds -ne '0.009') { throw 'Incorrect Japanese MSBuild timings' }
$previousSummary = $env:GITHUB_STEP_SUMMARY
try
{
    # Debug の失敗で通常回帰を開始できない場合も計測結果を残す
    $env:GITHUB_STEP_SUMMARY = Join-Path $root 'debug-only.md'
    & "$PSScriptRoot/Merge-ReleaseTestTimings.ps1" -Jobs $job -InputDirectory $buildRoot -Destination "$root/debug-only"
    if (!(Select-String -LiteralPath $env:GITHUB_STEP_SUMMARY -SimpleMatch 'ClCompile')) { throw 'Missing Debug summary' }
    $env:GITHUB_STEP_SUMMARY = Join-Path $root 'summary.md'
    & "$PSScriptRoot/Merge-ReleaseTestTimings.ps1" -Jobs $job -InputDirectory "$root/release-timings" -Destination $report
    if (!(Select-String -LiteralPath $env:GITHUB_STEP_SUMMARY -SimpleMatch 'regression-build')) { throw 'Missing summary' }
}
finally { $env:GITHUB_STEP_SUMMARY = $previousSummary }
$msbuild = @(Import-Csv "$report/msbuild.csv")
if ($msbuild.Count -ne 7 -or $msbuild[0].NonExclusiveSeconds -ne '3.25' -or
    $msbuild[2].Name -ne 'Cue.Head.vcxproj' -or $msbuild[3].Seconds -ne '2.5' -or
    $msbuild[4].Seconds -ne '1.234' -or $msbuild[5].Kind -ne 'Target' -or $msbuild[6].Kind -ne 'Task' -or
    (Select-String -LiteralPath "$report/msbuild.csv" -SimpleMatch 'private')) { throw 'Incorrect MSBuild report' }
$times = @(Import-Csv "$report/tests.csv")
if ((Compare-Object $tests $times.Test -CaseSensitive) -or
    ($times | Where-Object Status -eq Skipped).Test -cne 'Cue.Audio.Endpoints') { throw 'Incomplete timings' }
# 移動した試験も、実際に実行した組の時間として集計されることを確認する
foreach ($entry in $times)
{
    if ($entry.Group -cne $plan.Assignments[$entry.Test]) { throw "Incorrect timing group: $($entry.Test)" }
}
$workflow = @(Import-Csv "$report/workflow.csv")
if ($workflow.Count -ne 2 -or $workflow[0].Seconds -ne 30 -or $workflow[1].Seconds -ne 18) { throw 'Job timings differ' }
$phases = @(Import-Csv "$report/phases.csv")
if (@($phases | Where-Object Phase -eq CTest).Count -ne 8 -or
    ($phases | Where-Object { $_.Test -eq 'Cue.Editor.ProjectSwitch' -and
                              $_.Phase -eq 'ProjectSwitch.DXC' }).Seconds -cne '7.125' -or
    ($phases | Where-Object { $_.Test -eq 'Cue.Editor.MemoryPlay' -and
                              $_.Phase -eq 'LiveEditor.FirstRender' }).Seconds -cne '13.18' -or
    ($phases | Where-Object { $_.Test -eq 'Cue.Editor.EmbeddedPlay' -and
                              $_.Phase -eq 'LiveEditor.Describe' }).Seconds -cne '13.18' -or
    ($phases | Where-Object { $_.Test -eq 'Cue.Editor.EmbeddedPlay' -and
                              $_.Phase -eq 'HangRecovery.Recovery' }).Seconds -cne '1.51' -or
    @($phases | Where-Object Phase -eq LiveEdit.FirstView).Count -ne 2 -or
    ($phases | Where-Object Phase -eq InitialGraph.DXC).Seconds -cne '0' -or
    ($phases | Where-Object Phase -eq InitialGraph.PSO).Seconds -cne '0.012' -or
    ($phases | Where-Object Phase -eq InitialBuild).Seconds -ne '1.52' -or
    ($phases | Where-Object { $_.Frame -eq '1' -and $_.Phase -eq 'wait for completion' }).Seconds -ne '0.004' -or
    (Select-String -Path "$report/*.csv" -SimpleMatch 'noisy output')) { throw 'Incorrect phase extraction' }

function Assert-CuePlanRejected([string]$Reason, [scriptblock]$Action)
{
    try { & $Action *>&1 | Out-Null }
    catch { return }
    throw "Unexpectedly accepted: $Reason"
}

$fixture | Where-Object { $_ -notmatch 'Cue\.RotateCube\.Sample ' } | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'missing Sample' { & $runner -BuildDirectory $root -Plan }
$fixture + 'add_test(Additional cmake -E true)' | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'suite changed' { & $runner -BuildDirectory $root -Group regression-editor -ExpectedSuite $plan.Suite }
$fixture + 'set_tests_properties(Cue.Script.Play PROPERTIES FIXTURES_REQUIRED Graph)' | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'cross-group dependency' { & $runner -BuildDirectory $root -Plan }
$fixture + 'set_tests_properties(Cue.RotateCube.Sample PROPERTIES DISABLED TRUE)' | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'disabled integration' { & $runner -BuildDirectory $root -Group Sample -ExpectedSuite $plan.Suite }
$fixture + 'set_tests_properties(Cue.NewModule PROPERTIES SKIP_RETURN_CODE 0)' | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'unexpected skip' { & $runner -BuildDirectory $root -Group regression-editor -ExpectedSuite $plan.Suite }
$fixture -replace 'Cue\.Script\.Play cmake -E true', 'Cue.Script.Play cmake -E false' | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'failed test' { & $runner -BuildDirectory $root -Group regression-build -ExpectedSuite $plan.Suite }
$failed = Import-Csv "$root/release-timings/regression-build/regression-build-tests.csv" | Where-Object Status -eq Failed
if ($failed.Test -cne 'Cue.Script.Play') { throw 'Failed test lost its timing' }
Write-Host 'Release test plan checks passed'

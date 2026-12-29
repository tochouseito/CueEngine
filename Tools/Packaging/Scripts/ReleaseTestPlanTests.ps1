# 実際の CTest で試験の分担と、実行漏れ・意図しない Skip の拒否を確認する
$ErrorActionPreference = 'Stop'
$runner = Join-Path $PSScriptRoot 'Invoke-ReleaseTests.ps1'
$root = Join-Path $PSScriptRoot ('../../../out/release-plan-tests/' + [guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($root)
$definition = Join-Path $root 'CTestTestfile.cmake'
$pwsh = (Get-Process -Id $PID).Path.Replace('\', '/')
$tests = @('Cue.Sample', 'Cue.Audio.Endpoints', 'Cue.RotateCube.Sample', 'Cue.RotateCube.CueRuntime',
    'Cue.RotateCube.CueRuntimeAuthoring', 'Cue.RotateCube.CueRuntimeTables')
$fixture = @($tests | ForEach-Object {
    if ($_ -eq 'Cue.Audio.Endpoints')
    {
        "add_test($_ `"$pwsh`" -NoProfile -Command `"exit 77`")"
        "set_tests_properties($_ PROPERTIES SKIP_RETURN_CODE 77)"
    }
    else { "add_test($_ cmake -E true)" }
})
$fixture | Set-Content -LiteralPath $definition -Encoding utf8NoBOM
$plan = & $runner -BuildDirectory $root -Plan
if ($plan.Groups.Count -ne 5 -or $plan.Total -ne $tests.Count) { throw 'Unexpected partition size' }
foreach ($group in $plan.Groups)
{
    & $runner -BuildDirectory $root -Group $group -ExpectedSuite $plan.Suite
}
$actual = @(Get-ChildItem -LiteralPath $root -Filter 'release-*.txt' | Get-Content)
if (Compare-Object $tests $actual -CaseSensitive) { throw 'Duplicate or missing CTest selection' }

function Assert-CuePlanRejected([string]$Reason, [scriptblock]$Action)
{
    try { & $Action }
    catch { return }
    throw "Unexpectedly accepted: $Reason"
}

$fixture | Where-Object { $_ -notmatch 'Cue\.RotateCube\.Sample ' } | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'missing Sample' { & $runner -BuildDirectory $root -Plan }
$fixture + 'add_test(Additional cmake -E true)' | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'suite changed' { & $runner -BuildDirectory $root -Group regression -ExpectedSuite $plan.Suite }
$fixture + 'set_tests_properties(Cue.RotateCube.Sample PROPERTIES DISABLED TRUE)' | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'disabled integration' { & $runner -BuildDirectory $root -Group Sample -ExpectedSuite $plan.Suite }
$fixture + 'set_tests_properties(Cue.Sample PROPERTIES SKIP_RETURN_CODE 0)' | Set-Content -LiteralPath $definition
Assert-CuePlanRejected 'unexpected skip' { & $runner -BuildDirectory $root -Group regression -ExpectedSuite $plan.Suite }
Write-Host 'Release test plan checks passed'

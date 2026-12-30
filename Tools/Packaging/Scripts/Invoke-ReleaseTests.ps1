[CmdletBinding(DefaultParameterSetName='Plan')]
param(
    [Parameter(Mandatory, ParameterSetName='Plan')][switch]$Plan,
    [Parameter(Mandatory, ParameterSetName='Run')][string]$Group,
    [Parameter(Mandatory, ParameterSetName='Run')][string]$ExpectedSuite,
    [string]$BuildDirectory = 'out/build/windows-vs2026'
)

$ErrorActionPreference = 'Stop'
$timer = [Diagnostics.Stopwatch]::StartNew()
$directory = (Resolve-Path -LiteralPath $BuildDirectory).Path
$options = @('--test-dir', $directory, '-C', 'Debug')
$planJson = & ctest @options --show-only=json-v1
if ($LASTEXITCODE) { throw 'Cannot read the CTest plan' }

# 各 Runner で生成し直した絶対 Path は比較せず、同じ試験一覧を漏れなく分担する
$tests = @(($planJson | ConvertFrom-Json).tests)
$names = @($tests.name | Sort-Object -CaseSensitive)
if (!$names.Count -or ($names | Group-Object -CaseSensitive | Where-Object Count -gt 1))
{
    throw 'CTest plan is empty or contains duplicate names'
}
# Preview 65 の実測を基に分担する。新しい通常試験は必ず最後の組へ入れる
$groups = [ordered]@{}
$assignments = @{}
foreach ($name in $names)
{
    if ($name -cmatch '^Cue\.RotateCube\.([A-Za-z0-9_]+)$')
    {
        $key = $Matches[1]
    }
    elseif ($name -cmatch '^Cue\.Renderer\.DX12\.(FilterModern|FilterMesh)$')
    {
        # 2 経路で同じ Shader を再利用できるよう、余裕のある Editor 組にまとめて移す
        $key = 'regression-editor'
    }
    elseif ($name -cmatch '^Cue\.Renderer\.DX12\.(PostProcess|DebugViews|Filter.*|EffectParticles)$')
    {
        $key = 'regression-views'
    }
    elseif ($name -cmatch '^Cue\.(Renderer|Assets)\.')
    {
        $key = 'regression-renderer'
    }
    elseif ($name -cmatch '^Cue\.(Project|Script)\.')
    {
        $key = 'regression-build'
    }
    else
    {
        $key = 'regression-editor'
    }
    if (!$groups.Contains($key)) { $groups.Add($key, [Collections.Generic.List[string]]::new()) }
    $groups[$key].Add($name)
    $assignments.Add($name, $key)
}
foreach ($required in 'regression-views', 'regression-renderer', 'regression-build', 'regression-editor',
    'Sample', 'CueRuntime', 'CueRuntimeTables', 'CueRuntimeAuthoring')
{
    if (!$groups.Contains($required) -or !$groups[$required].Count) { throw "Missing required test group: $required" }
}
# CTest が Fixture から追加する依存先も同じ Runner に限定し、二重実行を開始前に拒否する
foreach ($test in $tests)
{
    foreach ($property in $test.properties)
    {
        if ($property.name -cne 'DEPENDS') { continue }
        foreach ($dependency in $property.value)
        {
            if ($assignments[$dependency] -cne $assignments[$test.name])
            {
                throw "CTest dependency crosses groups: $($test.name) -> $dependency"
            }
        }
    }
}
$partition = foreach ($name in $names) { "$($assignments[$name])/$name" }
$suite = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData(
    [Text.Encoding]::UTF8.GetBytes(($partition -join "`n"))))
if ($Plan)
{
    $matrix = ConvertTo-Json -InputObject @($groups.Keys) -Compress
    if ($env:GITHUB_OUTPUT)
    {
        "groups=$matrix" >> $env:GITHUB_OUTPUT
        "suite=$suite" >> $env:GITHUB_OUTPUT
    }
    return [pscustomobject]@{ Groups = @($groups.Keys); Suite = $suite; Total = $names.Count; Assignments = $assignments }
}

if ($suite -cne $ExpectedSuite -or $Group -cnotin $groups.Keys) { throw 'Unexpected CTest plan or group' }
$selected = @($groups[$Group])
$selection = Join-Path $directory "release-$Group.txt"
$report = Join-Path $directory "release-$Group.xml"
$selected | Set-Content -LiteralPath $selection -Encoding utf8NoBOM
$planTime = $timer.Elapsed
$timer.Restart()
& ctest @options --tests-from-file $selection --no-tests=error --output-on-failure --output-junit $report
$exitCode = $LASTEXITCODE
$testTime = $timer.Elapsed
$timer.Restart()

# 失敗時も JUnit から実行済みの試験時間を保存し、判定は元の終了コードと試験結果の両方で行う
[xml]$xml = Get-Content -LiteralPath $report -Raw -Encoding utf8
$cases = @($xml.testsuite.testcase)
$results = foreach ($case in $cases)
{
    $status = 'Failed'
    if ($case.status -ceq 'run' -and !$case.SelectSingleNode('failure|error|skipped')) { $status = 'Passed' }
    elseif ($case.status -ceq 'notrun' -and $case.skipped.message -ceq 'SKIP_RETURN_CODE=77' -and
        $case.name -cin @('Cue.Renderer.DX12.RayScene', 'Cue.Audio.Endpoints'))
    {
        Write-Warning "Hardware unavailable: $($case.name)"
        $status = 'Skipped'
    }
    [pscustomobject]@{
        Attempt = $env:GITHUB_RUN_ATTEMPT
        Group = $Group
        Test = $case.name
        Status = $status
        Seconds = $case.time
    }
}
$hasMismatch = $cases.Count -ne $selected.Count -or (Compare-Object $selected $cases.name -CaseSensitive)
$phases = [ordered]@{ Plan = $planTime; CTest = $testTime; Verify = $timer.Elapsed }
& "$PSScriptRoot/Export-ReleaseTestTimings.ps1" -Directory $directory -Group $Group -Results @($results) -Phases $phases
if ($exitCode) { throw "CTest failed for $Group (exit $exitCode)" }
if ($hasMismatch) { throw "CTest results differ from the $Group selection" }
if ($results.Status -contains 'Failed') { throw "Required test did not pass in $Group" }
Write-Host "$Group verified $($cases.Count) of $($names.Count) tests"

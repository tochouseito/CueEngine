[CmdletBinding(DefaultParameterSetName='Plan')]
param(
    [Parameter(Mandatory, ParameterSetName='Plan')][switch]$Plan,
    [Parameter(Mandatory, ParameterSetName='Run')][string]$Group,
    [Parameter(Mandatory, ParameterSetName='Run')][string]$ExpectedSuite,
    [string]$BuildDirectory = 'out/build/windows-vs2026'
)

$ErrorActionPreference = 'Stop'
$directory = (Resolve-Path -LiteralPath $BuildDirectory).Path
$options = @('--test-dir', $directory, '-C', 'Debug')
$planJson = & ctest @options --show-only=json-v1
if ($LASTEXITCODE) { throw 'Cannot read the CTest plan' }

# 各 Runner で生成し直した絶対 Path は比較せず、同じ試験一覧を漏れなく分担する
$names = @(($planJson | ConvertFrom-Json).tests.name | Sort-Object -CaseSensitive)
if (!$names.Count -or ($names | Group-Object -CaseSensitive | Where-Object Count -gt 1))
{
    throw 'CTest plan is empty or contains duplicate names'
}
$groups = [ordered]@{ regression = [Collections.Generic.List[string]]::new() }
foreach ($name in $names)
{
    if ($name -cmatch '^Cue\.RotateCube\.([A-Za-z0-9_]+)$')
    {
        $groups.Add($Matches[1], @($name))
    }
    else
    {
        $groups.regression.Add($name)
    }
}
foreach ($required in 'regression', 'Sample', 'CueRuntime', 'CueRuntimeTables', 'CueRuntimeAuthoring')
{
    if (!$groups.Contains($required) -or !$groups[$required].Count) { throw "Missing required test group: $required" }
}
$suite = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData(
    [Text.Encoding]::UTF8.GetBytes(($names -join "`n"))))
if ($Plan)
{
    $matrix = ConvertTo-Json -InputObject @($groups.Keys) -Compress
    if ($env:GITHUB_OUTPUT)
    {
        "groups=$matrix" >> $env:GITHUB_OUTPUT
        "suite=$suite" >> $env:GITHUB_OUTPUT
    }
    return [pscustomobject]@{ Groups = @($groups.Keys); Suite = $suite; Total = $names.Count }
}

if ($suite -cne $ExpectedSuite -or $Group -cnotin $groups.Keys) { throw 'Unexpected CTest plan or group' }
$selected = @($groups[$Group])
$selection = Join-Path $directory "release-$Group.txt"
$report = Join-Path $directory "release-$Group.xml"
$selected | Set-Content -LiteralPath $selection -Encoding utf8NoBOM
& ctest @options --tests-from-file $selection --no-tests=error --output-on-failure --output-junit $report
if ($LASTEXITCODE) { throw "CTest failed for $Group" }

# CTest は一覧の未知の名前を無視する。結果に過不足がある場合や、必須試験が Skip された場合も公開を止める
[xml]$xml = Get-Content -LiteralPath $report -Raw -Encoding utf8
$cases = @($xml.testsuite.testcase)
if ($cases.Count -ne $selected.Count -or (Compare-Object $selected $cases.name -CaseSensitive))
{
    throw "CTest results differ from the $Group selection"
}
foreach ($case in $cases)
{
    if ($case.status -ceq 'run' -and !$case.SelectSingleNode('failure|error|skipped')) { continue }
    if ($case.status -ceq 'notrun' -and $case.skipped.message -ceq 'SKIP_RETURN_CODE=77' -and
        $case.name -cin @('Cue.Renderer.DX12.RayScene', 'Cue.Audio.Endpoints'))
    {
        Write-Warning "Hardware unavailable: $($case.name)"
        continue
    }
    throw "Required test did not pass: $($case.name)"
}
Write-Host "$Group verified $($cases.Count) of $($names.Count) tests"

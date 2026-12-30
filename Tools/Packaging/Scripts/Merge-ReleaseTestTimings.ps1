[CmdletBinding()]
param(
    [Parameter(Mandatory)][object[]]$Jobs,
    [Parameter(Mandatory)][string]$InputDirectory,
    [Parameter(Mandatory)][string]$Destination
)

$ErrorActionPreference = 'Stop'
[void][IO.Directory]::CreateDirectory($Destination)

# 並列 Job の時間は足し合わせず、試行番号と実際の開始・終了を残す
function Get-CueWorkflowTimings
{
    foreach ($job in $Jobs)
    {
        if (!$job.completed_at) { continue }
        foreach ($item in @($job) + @($job.steps))
        {
            if (!$item.started_at -or !$item.completed_at) { continue }
            $start = ([DateTimeOffset]$item.started_at).UtcDateTime
            $end = ([DateTimeOffset]$item.completed_at).UtcDateTime
            [pscustomobject]@{
                Tag = $env:CUE_RELEASE_TAG
                RunId = $job.run_id
                Attempt = $job.run_attempt
                Job = $job.name
                StepNumber = $item.number
                Step = if ($item.number) { $item.name } else { '' }
                Status = $item.conclusion
                StartUtc = $start.ToString('o')
                EndUtc = $end.ToString('o')
                Seconds = ($end - $start).TotalSeconds
            }
        }
    }
}

Get-CueWorkflowTimings | Export-Csv -LiteralPath "$Destination/workflow.csv" -Encoding utf8BOM
if (!(Test-Path -LiteralPath $InputDirectory)) { return }
foreach ($kind in 'tests', 'phases')
{
    $files = @(Get-ChildItem -LiteralPath $InputDirectory -Filter "*-$kind.csv" -File -Recurse | Sort-Object Name)
    if (!$files.Count) { continue }
    $rows = @($files | ForEach-Object { Import-Csv -LiteralPath $_.FullName })
    $rows | Export-Csv -LiteralPath "$Destination/$kind.csv" -Encoding utf8BOM
}

# 準備段階の失敗時も、取得できた工程や他の組の計測は残す
if (!$env:GITHUB_STEP_SUMMARY -or !(Test-Path -LiteralPath "$Destination/tests.csv") -or
    !(Test-Path -LiteralPath "$Destination/phases.csv")) { return }
$tests = @(Import-Csv -LiteralPath "$Destination/tests.csv")
$summary = @(
    "### 公開試験の計測結果（取得 $($tests.Count) 件）"
    ''
    '| グループ | 試行 | 成功 | 失敗 | Skip | CTest 秒 |'
    '|---|---:|---:|---:|---:|---:|'
    foreach ($phase in (Import-Csv -LiteralPath "$Destination/phases.csv"))
    {
        if ($phase.Test -or $phase.Phase -ne 'CTest') { continue }
        $group = @($tests | Where-Object Group -CEQ $phase.Group)
        $passed = @($group | Where-Object Status -EQ Passed).Count
        $failed = @($group | Where-Object Status -EQ Failed).Count
        $skipped = @($group | Where-Object Status -EQ Skipped).Count
        $seconds = [math]::Round([double]$phase.Seconds, 2)
        "| $($phase.Group) | $($phase.Attempt) | $passed | $failed | $skipped | $seconds |"
    }
    ''
    '#### 所要時間の長い試験'
    ''
    '| 試験 | 結果 | 秒 |'
    '|---|---|---:|'
    foreach ($test in ($tests | Sort-Object { [double]$_.Seconds } -Descending | Select-Object -First 10))
    {
        "| $($test.Test) | $($test.Status) | $($test.Seconds) |"
    }
)
$summary | Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Encoding utf8

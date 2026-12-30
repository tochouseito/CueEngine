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
foreach ($kind in 'tests', 'phases', 'msbuild')
{
    $files = @(Get-ChildItem -LiteralPath $InputDirectory -Filter "*-$kind.csv" -File -Recurse | Sort-Object Name)
    if (!$files.Count) { continue }
    $rows = @($files | ForEach-Object { Import-Csv -LiteralPath $_.FullName })
    $rows | Export-Csv -LiteralPath "$Destination/$kind.csv" -Encoding utf8BOM
}

# Debug で停止した場合は CTest の結果がない。取得済みの計測だけで調査できるようにする
if (!$env:GITHUB_STEP_SUMMARY) { return }
if (Test-Path -LiteralPath "$Destination/msbuild.csv")
{
    $build = @(Import-Csv -LiteralPath "$Destination/msbuild.csv")
    $buildSummary = @(
        "### Debug MSBuild（試行 $($build[0].Attempt)）"
        ''
        'プロジェクトの延べ時間上位 5 件。参照解決や待機を含む。'
        ''
        '| プロジェクト | 呼出回数 | 延べ秒 |'
        '|---|---:|---:|'
        foreach ($item in ($build | Where-Object Kind -eq Project |
            Sort-Object { [double]$_.Seconds } -Descending | Select-Object -First 5))
        {
            "| $($item.Name) | $($item.Calls) | $($item.Seconds) |"
        }
        ''
        'ビルド階層の排他時間上位 5 件。非排他時間には依存先のビルドなどを含む。'
        ''
        '| プロジェクト | 排他秒 | 非排他秒 | 合計秒 |'
        '|---|---:|---:|---:|'
        foreach ($item in ($build | Where-Object Kind -eq Hierarchy |
            Sort-Object { [double]$_.ExclusiveSeconds } -Descending | Select-Object -First 5))
        {
            "| $($item.Name) | $($item.ExclusiveSeconds) | $($item.NonExclusiveSeconds) | $($item.Seconds) |"
        }
        ''
        'ターゲットは並列実行を含む延べ時間。ジョブの経過時間とは別に比較する。'
        ''
        '| ターゲット | 呼出回数 | 延べ秒 |'
        '|---|---:|---:|'
        foreach ($item in ($build | Where-Object { $_.Kind -eq 'Target' -and
            $_.Name -in 'ClCompile', 'Link', 'Lib', 'ResolveProjectReferences', 'CustomBuild' }))
        {
            "| $($item.Name) | $($item.Calls) | $($item.Seconds) |"
        }
        ''
    )
    $buildSummary | Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Encoding utf8
}

if (!(Test-Path -LiteralPath "$Destination/tests.csv") -or !(Test-Path -LiteralPath "$Destination/phases.csv")) { return }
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

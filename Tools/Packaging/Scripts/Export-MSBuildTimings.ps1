[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Log,
    [Parameter(Mandatory)][string]$Destination
)

$ErrorActionPreference = 'Stop'
$culture = [Globalization.CultureInfo]::InvariantCulture

# 実行コマンドや環境変数を含む生ログから、時間と識別子だけを持ち出す
function New-CueBuildTiming([string]$Kind, [string]$Name, [int]$Calls, [double]$Seconds, $Exclusive = $null)
{
    [pscustomobject]@{
        Attempt = $env:GITHUB_RUN_ATTEMPT
        Kind = $Kind
        Name = $Name
        Calls = $Calls
        Seconds = $Seconds.ToString('0.###', $culture)
        ExclusiveSeconds = if ($null -ne $Exclusive) { $Exclusive.ToString('0.###', $culture) }
        NonExclusiveSeconds = if ($null -ne $Exclusive) { ($Seconds - $Exclusive).ToString('0.###', $culture) }
    }
}

function Get-CueBuildTimings
{
    $section = ''
    $duration = '(\d+(?:\.\d+)?)\s*(?:s|秒)\s+'
    $projectRow = '^[\s|.]*\d+\s*:\s*' + $duration + $duration + '.*[\\/]([\w.-]+\.\w+proj)\s+\((?:Build)?\)\s*$'
    foreach ($line in [IO.File]::ReadLines((Resolve-Path -LiteralPath $Log).Path))
    {
        switch -Regex ($line.Trim())
        {
            '^ID\s*:\s*(Exclusive Time|排他時間)' { $section = 'Hierarchy' }
            '^(Project Evaluation Performance Summary|プロジェクト評価パフォーマンスの概要):$' { $section = 'Evaluation' }
            '^(Project Performance Summary|プロジェクト パフォーマンスの概要):$' { $section = 'Project' }
            '^(Target Performance Summary|ターゲット パフォーマンスの概要):$' { $section = 'Target' }
            '^(Task Performance Summary|タスク パフォーマンスの概要):$' { $section = 'Task' }
            '^$' { $section = '' }
        }
        if (!$section) { continue }

        if ($section -eq 'Hierarchy')
        {
            # -ds の既定 Build だけを採取し、参照先のメタデータ問い合わせを除く
            if ($line -match $projectRow)
            {
                New-CueBuildTiming Hierarchy $Matches[3] 1 ([double]$Matches[2]) ([double]$Matches[1])
            }
            continue
        }

        # PerformanceSummary は並列実行したものも含めた呼び出し時間の合計
        if ($line -notmatch '^\s*(\d+)\s*(?:ms|ミリ秒)\s+(.+?)\s+(\d+)\s+(?:calls?|回呼び出し)\s*$') { continue }
        $name = $Matches[2]
        $calls = [int]$Matches[3]
        $seconds = [double]$Matches[1] / 1000
        if ($section -in 'Evaluation', 'Project')
        {
            # プロジェクト集計の直下には個別の問い合わせも並ぶ。二重に数えない
            $name = $name -replace '^.*[\\/]', ''
            if ($name -notmatch '\.\w+proj$') { continue }
        }
        if ($name -match '^[\w.-]+$')
        {
            New-CueBuildTiming $section $name $calls $seconds
        }
    }
}

$rows = @(Get-CueBuildTimings)
foreach ($section in 'Hierarchy', 'Evaluation', 'Project', 'Target', 'Task')
{
    if ($section -notin $rows.Kind) { Write-Warning "Missing MSBuild timing section: $section" }
}
if ($rows.Count)
{
    $rows | Export-Csv -LiteralPath $Destination -Encoding utf8BOM
}

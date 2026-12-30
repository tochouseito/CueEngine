[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Directory,
    [Parameter(Mandatory)][string]$Group,
    [Parameter(Mandatory)][object[]]$Results,
    [Parameter(Mandatory)][System.Collections.IDictionary]$Phases
)

$ErrorActionPreference = 'Stop'
$destination = Join-Path $Directory "release-timings/$Group"
[void][IO.Directory]::CreateDirectory($destination)
$Results | Export-Csv -LiteralPath "$destination/$Group-tests.csv" -Encoding utf8BOM

function New-CuePhase([string]$Test, [string]$Phase, [double]$Milliseconds, [string]$Frame = '')
{
    [pscustomobject]@{
        Attempt = $env:GITHUB_RUN_ATTEMPT
        Group = $Group
        Test = $Test
        Phase = $Phase
        Frame = $Frame
        Seconds = ($Milliseconds / 1000).ToString('0.######', [Globalization.CultureInfo]::InvariantCulture)
    }
}

function Get-CueTestPhases
{
    foreach ($phase in $Phases.Keys)
    {
        New-CuePhase '' $phase $Phases[$phase].TotalMilliseconds
    }

    # 成功時の JUnit は標準出力が途中で切れる。LastTest.log から既知の計測行だけを抽出し、生ログは配布しない
    $log = Join-Path $Directory 'Testing/Temporary/LastTest.log'
    if (!(Test-Path -LiteralPath $log)) { return }
    $test = ''
    $previousKey = ''
    $start = 0
    $next = @{
        'initializing window and backend' = 'creating swap chain and renderer'
        'creating swap chain and renderer' = 'preparing initial graph, shaders and pipelines'
        'preparing initial graph, shaders and pipelines' = 'initial graph ready'
        'record and submit' = 'wait for completion'
        'wait for completion' = 'completed'
    }
    foreach ($line in [IO.File]::ReadLines($log))
    {
        if ($line -cmatch '^\d+/\d+ Testing: (.+)$')
        {
            $test = $Matches[1]
            $previousKey = ''
            if ($test -cnotin $Results.Test) { $test = '' }
            continue
        }
        if (!$test) { continue }
        if ($line -cmatch '^(?:-- )?CueTestPhase ([a-zA-Z0-9_.-]+) (\d+) ms$')
        {
            New-CuePhase $test $Matches[1] $Matches[2]
        }
        elseif (($test -ceq 'Cue.Editor.ProjectSwitch' -and
                 $line -cmatch '^ProjectSwitch DXIL hits=\d+ compiles=\d+ PSO misses=\d+$') -or
                ($test -cin 'Cue.Editor.EmbeddedPlay', 'Cue.Editor.MemoryPlay' -and
                 $line -cmatch '^(LiveEditor|RecoveryEditor) DXIL hits=\d+ compiles=\d+ PSO misses=\d+$'))
        {
            # 成功時もキャッシュの利用実績を Job に残し、時間の CSV には回数を混ぜない
            Write-Host $line
        }
        elseif ($line -cmatch '^\[(\d+) ms\] SceneRenderer test=(\d+) frame=(\d+) (.+)$')
        {
            # 記録と完了待ちを分ける。欠けた行や次の Frame の時刻から区間を推定しない
            $time = [long]$Matches[1]
            $key = "$($Matches[2])/$($Matches[3])"
            $stage = $Matches[4]
            if ($time -ge $start -and $key -ceq $previousKey -and $next[$previous] -ceq $stage)
            {
                New-CuePhase $test $previous ($time - $start) $Matches[3]
            }
            $previous = $stage
            $previousKey = $key
            $start = $time
        }
    }
}

Get-CueTestPhases | Export-Csv -LiteralPath "$destination/$Group-phases.csv" -Encoding utf8BOM

param(
    [Parameter(Mandatory)][string]$Project,
    [ValidateSet('Debug','Development','Release')][string]$Configuration = 'Debug',
    [string]$BuildTree = 'out/build/windows-vs2026',
    [string]$Output = 'out/Timeline336/results'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Resolve-Path -LiteralPath $Project).Path
$build = (Resolve-Path -LiteralPath $BuildTree).Path
$test = Join-Path $build "Engine/Tests/$Configuration/CueTimelineFlightTests.exe"
$playHost = Join-Path $build "bin/$Configuration/CuePlayHost.exe"
$scene = Join-Path $root 'Content/Scenes/Flight.cuescene'
$runtime = Join-Path $root "Build/Windows/x64/$Configuration"
$app = Join-Path $runtime 'App'
$module = Join-Path $runtime 'Runtime/TimelineFlightGame.dll'
$prefix = '336a1000-a0b1-4c25-86d9-000000000'
if (!(Select-String -LiteralPath (Join-Path $app 'GameStartup.cueapp') -Pattern "^projectId=$($prefix)000$" -Quiet)) {
    throw 'Use the packaged TimelineFlight sample.'
}
$run = Join-Path $Output ([guid]::NewGuid().ToString('N'))
$results = (New-Item -ItemType Directory -Path $run -Force).FullName

# 配布用に Cook した Scene と同じ内容を、Editor の操作で再構成してから開き直す
$saved = Join-Path (New-Item -ItemType Directory -Path (Join-Path $results 'Scenes')).FullName 'Flight.cuescene'
& $test --author $scene $saved
if ($LASTEXITCODE -ne 0 -or
    [IO.File]::ReadAllText($scene).ReplaceLineEndings() -cne [IO.File]::ReadAllText($saved).ReplaceLineEndings()) {
    throw 'The saved TimelineFlight scene differs from the input.'
}

# ID は共通の接頭辞だけ省略する。速度で回数が変わる区間と同時刻の保存順を独立に検査する
$begin = '102 enter 0','105 enter 0'
$change = '102 leave 2000','103 enter 2000','105 leave 2000','106 enter 2000'
$wrap = @('103 leave 4000','106 leave 4000') + $begin
$lap = '202 enter 3000','204 enter 4500','206 trigger 6750','202 leave 8500','204 leave 9750'
$expected = @('begin') + $begin + @('pause','resume') + $lap[0..1] + $change + $lap[2..4] +
    @('fast') + $wrap + $lap + $change + $lap + $wrap +
    @('seek','102 restore 1000','105 restore 1000','202 restore 6000','204 restore 6000',
      'stop','102 leave 0','105 leave 0','202 leave 0','204 leave 0','restart') +
    $begin + @('102 leave 0','105 leave 0','done')
$bindings = @{
    '102' = '100|101|102|'; '103' = '100|101|103|'
    '105' = '100|104|105|005'; '106' = '100|104|106|005'
    '202' = '200|201|202|006'; '204' = '200|203|204|003'; '206' = '200|205|206|005'
}
$reference = @(
    foreach ($entry in $expected) {
        if ($entry -match '^(\d+) (\w+) (\d+)$') {
            $id, $action, $position = $Matches[1], $Matches[2], $Matches[3]
            $binding = $bindings[$id] -replace '(\d{3})', ($prefix + '$1')
            "Flight|event|$binding|$action|$position"
        } else {
            "Flight|$entry"
        }
    }
)

function Test-FlightLog([string]$Name, [string[]]$Lines) {
    $lines | Set-Content -LiteralPath (Join-Path $results "$Name.log")
    if ($Lines -match 'Timeline\.(audio|target|effect|camera|prefab)\.| / timeline=' -or
        ($Name.StartsWith('Play') -and !($Lines -match 'Flight snapshots: .*audio=1'))) {
        throw "Timeline or audio output unavailable. See $results/$Name.log"
    }
    $events = @(
        foreach ($line in $Lines) {
            $at = $line.IndexOf('Flight|', [StringComparison]::Ordinal)
            if ($at -ge 0) {
                # 製品ログの呼出元ファイル名などを除き、区切り文字と空の対象 ID はそのまま残す
                $line.Substring($at).Split(' ', 2)[0]
            }
        }
    )
    $events | Set-Content -LiteralPath (Join-Path $results "$Name.txt")
    for ($i = 0; $i -lt [Math]::Max($reference.Length, $events.Length); ++$i) {
        if ($events[$i] -cne $reference[$i]) {
            throw "$Name row $($i+1) expected [$($reference[$i])] got [$($events[$i])]. See $results"
        }
    }
    $order = 0
    $counts = @{}
    foreach ($row in $events) {
        if (!$row.StartsWith('Flight|event|')) { continue }
        $tag, $kind, $timeline, $track, $id, $target, $action, $position = $row.Split('|')
        $counts[$id] += 1
        [pscustomobject]@{
            Run = $Name; Order = ++$order; Timeline = $timeline; Track = $track; Event = $id
            Occurrence = $counts[$id]; Target = $target; Action = $action
            Position = $position; Unit = $(if ($timeline.EndsWith('100')) { 'ms' } else { 'mm' })
        }
    }
}

# 生成した App だけを通常終了させる。非表示の Window も PID とクラス名の両方で識別する
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class TimelineFlightWindow
{
    private delegate bool Visit(IntPtr window, IntPtr context);
    [DllImport("user32.dll")]
    private static extern bool EnumWindows(Visit callback, IntPtr context);
    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetClassName(IntPtr window, StringBuilder name, int capacity);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern bool PostMessage(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);

    public static void Close(uint id)
    {
        EnumWindows((window, context) =>
        {
            GetWindowThreadProcessId(window, out uint owner);
            if (owner == id)
            {
                var name = new StringBuilder(256);
                GetClassName(window, name, name.Capacity);
                if (name.ToString().StartsWith("CueEngineWindow_", StringComparison.Ordinal))
                {
                    const uint WM_CLOSE = 0x10;
                    return !PostMessage(window, WM_CLOSE, IntPtr.Zero, IntPtr.Zero);
                }
            }
            return true;
        }, IntPtr.Zero);
    }
}
'@

function Invoke-FlightApp {
    $logRoot = Join-Path $env:LOCALAPPDATA 'CueEngine/TimelineFlight/logs'
    $log = $null
    $process = Start-Process -FilePath (Join-Path $app 'TimelineFlight.exe') -WorkingDirectory $app -WindowStyle Hidden -PassThru
    try {
        $watch = [Diagnostics.Stopwatch]::StartNew()
        while (!$process.HasExited -and $watch.Elapsed.TotalSeconds -lt 75) {
            if (!$log) {
                $log = Get-ChildItem -LiteralPath $logRoot -File -Filter "CueEngine-*-$($process.Id)-0.log" -ErrorAction SilentlyContinue |
                    Where-Object { $_.LastWriteTime -ge $process.StartTime } |
                    Sort-Object LastWriteTime -Descending | Select-Object -First 1
            }
            if ($log -and (Select-String -LiteralPath $log.FullName -Pattern 'Flight\|done|\[(Error|Fatal)\]' -Quiet)) {
                break
            }
            Start-Sleep -Milliseconds 80
        }
    } finally {
        if (!$process.HasExited) {
            [TimelineFlightWindow]::Close($process.Id)
            if (!$process.WaitForExit(15000)) {
                $process.Kill()
                throw "TimelineFlight did not stop. See $log"
            }
        }
    }
    if (!$log -or $process.ExitCode -ne 0) {
        throw "TimelineFlight failed. Exit $($process.ExitCode) log $log"
    }
    $lines = Get-Content -LiteralPath $log.FullName
    if (!($lines -match 'WindowsHost: stopped') -or $lines -match '\[(Error|Fatal)\]') {
        throw "Unexpected stop or error in $log"
    }
    $lines
}

# 各回を新しいプロセスで始め、二度目に前回の通知や生成済みの編隊が残らないことを調べる
Write-Host "Results $results"
$rows = foreach ($iteration in 1..2) {
    $outputLines = & $test --play $scene $playHost $module
    if ($LASTEXITCODE -ne 0) {
        $outputLines | Set-Content -LiteralPath (Join-Path $results "Play$iteration.log")
        throw "Play $iteration failed ($LASTEXITCODE)."
    }
    Test-FlightLog "Play$iteration" $outputLines
    Test-FlightLog "App$iteration" (Invoke-FlightApp)
}
$rows | Export-Csv -LiteralPath (Join-Path $results 'Events.csv')
$rows | Group-Object Run | Select-Object Name, Count

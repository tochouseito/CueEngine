param(
    [Parameter(Mandatory)][string]$App
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $App).Path
$startup = Join-Path $root 'GameStartup.cueapp'
$original = [IO.File]::ReadAllBytes($startup)
$settings = [Text.Encoding]::UTF8.GetString($original)
if ($settings -notmatch '(?m)^projectId=327a1000-a0b1-4c25-86d9-000000000000\r?$' -or
    $settings -match '(?m)^display=' -or $settings -notmatch '(?m)^windowWidth=1280\r?$' -or
    $settings -notmatch '(?m)^windowHeight=720\r?$' -or $settings -notmatch '(?m)^targetFramesPerSecond=60\r?$') {
    throw 'Use the packaged CameraAim sample with default display settings.'
}

# 実マウスは動かさず、この試験が起動した App のクライアント座標で入力する
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class AimWindow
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

    public static bool Send(uint id, int x, bool close)
    {
        bool sent = false;
        EnumWindows((window, context) =>
        {
            GetWindowThreadProcessId(window, out uint owner);
            if (owner != id)
            {
                return true;
            }
            var name = new StringBuilder(256);
            GetClassName(window, name, name.Capacity);
            if (!name.ToString().StartsWith("CueEngineWindow_", StringComparison.Ordinal))
            {
                return true;
            }
            const uint WM_SETFOCUS = 7, WM_LBUTTONUP = 0x202, WM_CLOSE = 0x10;
            sent = close ? PostMessage(window, WM_CLOSE, IntPtr.Zero, IntPtr.Zero)
                         : PostMessage(window, WM_SETFOCUS, IntPtr.Zero, IntPtr.Zero) &&
                           PostMessage(window, WM_LBUTTONUP, IntPtr.Zero, new IntPtr((360 << 16) | (x & 65535)));
            return !sent;
        }, IntPtr.Zero);
        return sent;
    }
}
'@

foreach ($aspect in @('16,9', '4,3')) {
    $edge = if ($aspect -eq '16,9') { 1152 } else { 1024 }
    $outside = if ($aspect -eq '16,9') { -1 } else { 80 }
    $process = $null
    $log = $null
    try {
        # 検証用コピーの起動設定だけを切り替え、例外時も元のバイト列へ戻す
        [IO.File]::WriteAllText($startup, $settings.TrimEnd() + "`ndisplay=1280,720,60,0,0,0,$aspect,0,0`n")
        $process = Start-Process -FilePath (Join-Path $root 'CameraAim.exe') -WorkingDirectory $root -WindowStyle Hidden -PassThru
        $watch = [Diagnostics.Stopwatch]::StartNew()
        $logRoot = Join-Path $env:LOCALAPPDATA 'CueEngine/CameraAim/logs'
        $started = $false
        while (!$process.HasExited -and $watch.Elapsed.TotalSeconds -lt 90) {
            if (!$log) {
                $log = Get-ChildItem -LiteralPath $logRoot -File -Filter "CueEngine-*-$($process.Id)-0.log" -ErrorAction SilentlyContinue |
                    Sort-Object LastWriteTime -Descending | Select-Object -First 1
            }
            if ($log -and (Select-String -LiteralPath $log.FullName -Pattern 'Aim (Rail|Blend|Shake)' -Quiet)) {
                $started = $true
                break
            }
            Start-Sleep -Milliseconds 100
        }
        if (!$started) {
            throw "CameraAim startup failed. Log $log"
        }
        $watch.Restart()
        # 右端を長めに保ち、標的の通過と背景への命中をそれぞれ観測する
        while (!$process.HasExited -and $watch.Elapsed.TotalSeconds -lt 14) {
            $x = if ($watch.ElapsedMilliseconds % 375 -lt 105) { 640 } else { $edge }
            if (![AimWindow]::Send($process.Id, $x, $false)) {
                throw 'No CameraAim window'
            }
            Start-Sleep -Milliseconds 22
        }
        for ($i = 0; $i -lt 24 -and !$process.HasExited; $i++) {
            [void][AimWindow]::Send($process.Id, $outside, $false)
            Start-Sleep -Milliseconds 30
        }
    } finally {
        if ($process -and !$process.HasExited) {
            [void][AimWindow]::Send($process.Id, 0, $true)
            [void]$process.WaitForExit(15000)
        }
        [IO.File]::WriteAllBytes($startup, $original)
    }
    $lines = Get-Content -LiteralPath $log.FullName
    $events = @($lines | Where-Object { $_ -match 'Aim (Rail|Blend|Shake)' })
    "$aspect CameraAim $($log.FullName) events=$($events.Count) exit=$($process.ExitCode)"
    if (!$process.HasExited -or $process.ExitCode -ne 0 -or !($lines -match 'WindowsHost: stopped') -or
        $lines -match 'Aim projection mismatch|\[(Error|Fatal)\]' -or $events[-1] -notmatch 'Outside') {
        throw 'Unexpected exit, projection error or pointer outside the viewport was accepted.'
    }
    foreach ($mode in @('Rail', 'Blend', 'Shake')) {
        foreach ($value in @('Cover', 'Backstop', 'Target', 'Visible', 'Occluded', 'Offscreen')) {
            if (!($events -match "Aim $mode .*\b$value\b")) {
                throw "Missing $mode / $value"
            }
        }
    }
}

param(
    [Parameter(Mandatory)][int]$EditorProcessId,
    [Parameter(Mandatory)][guid]$Session
)
$ErrorActionPreference = 'Stop'

# 同名の別プロセスを撮影しない。PID 再利用を避けるため確認中はプロセスへの参照を保持する
$process = Get-Process -Id $EditorProcessId
$null = $process.Handle
$editor = Get-CimInstance Win32_Process -Filter "ProcessId = $EditorProcessId"
if ($editor.Name -ne 'CueEditorHost.exe' -or
    $editor.CommandLine -notmatch "(?:^|\s)--mcp-(?:session|control)\s+\x22?$Session\x22?(?:\s|$)") {
    throw 'Unknown editor'
}

Add-Type -AssemblyName System.Drawing.Common
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class EditorFrame
{
    [StructLayout(LayoutKind.Sequential)]
    public struct Rect { public int left, top, right, bottom; }
    private delegate bool Visit(IntPtr window, IntPtr context);
    [DllImport("user32.dll")]
    private static extern bool EnumWindows(Visit callback, IntPtr context);
    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetClassName(IntPtr window, StringBuilder name, int capacity);
    [DllImport("user32.dll")]
    public static extern bool GetClientRect(IntPtr window, out Rect rect);
    [DllImport("user32.dll")]
    private static extern bool PrintWindow(IntPtr window, IntPtr hdc, uint flags);
    [DllImport("user32.dll")]
    private static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);

    public static IntPtr Find(uint processId)
    {
        SetThreadDpiAwarenessContext(new IntPtr(-4));
        var result = IntPtr.Zero;
        EnumWindows((window, context) =>
        {
            GetWindowThreadProcessId(window, out uint owner);
            if (owner == processId)
            {
                var name = new StringBuilder(256);
                GetClassName(window, name, name.Capacity);
                if (name.ToString().StartsWith("CueEngineWindow_", StringComparison.Ordinal))
                {
                    result = window;
                    return false;
                }
            }
            return true;
        }, IntPtr.Zero);
        return result;
    }

    public static bool Capture(IntPtr window, uint processId, IntPtr hdc)
    {
        const uint PW_CLIENTONLY = 1;
        const uint PW_RENDERFULLCONTENT = 2;
        GetWindowThreadProcessId(window, out uint owner);
        return owner == processId && PrintWindow(window, hdc, PW_CLIENTONLY | PW_RENDERFULLCONTENT);
    }
}
'@

$window = [EditorFrame]::Find($EditorProcessId)
$rect = [EditorFrame+Rect]::new()
if ($window -eq [IntPtr]::Zero -or ![EditorFrame]::GetClientRect($window, [ref]$rect) -or
    $rect.right -le 0 -or $rect.bottom -le 0 -or [long]$rect.right * $rect.bottom -gt 16777216) {
    throw 'Invalid editor client'
}
$image = [Drawing.Bitmap]::new($rect.right, $rect.bottom, [Drawing.Imaging.PixelFormat]::Format32bppRgb)
try {
    $graphics = [Drawing.Graphics]::FromImage($image)
    try {
        $dc = $graphics.GetHdc()
        try {
            if ($process.HasExited -or ![EditorFrame]::Capture($window, $EditorProcessId, $dc)) {
                throw 'No editor image'
            }
        }
        finally {
            $graphics.ReleaseHdc($dc)
        }
    }
    finally {
        $graphics.Dispose()
    }
    # 最小化中に黒一色などの無効な画像しか得られなければ失敗を返す
    $first = $image.GetPixel(0, 0).ToArgb()
    $uniform = $true
    for ($y = 0; $y -lt $image.Height -and $uniform; $y += 13) {
        for ($x = 0; $x -lt $image.Width; $x += 13) {
            if ($image.GetPixel($x, $y).ToArgb() -ne $first) {
                $uniform = $false
                break
            }
        }
    }
    if ($uniform) { throw 'Blank image' }
    $output = [IO.MemoryStream]::new()
    try {
        $image.Save($output, [Drawing.Imaging.ImageFormat]::Png)
        [Console]::Write([Convert]::ToBase64String($output.ToArray()))
    }
    finally {
        $output.Dispose()
    }
}
finally {
    $image.Dispose()
    $process.Dispose()
}

param(
    [Parameter(Mandatory)][int]$EditorProcessId,
    [Parameter(Mandatory)][guid]$Session
)
$ErrorActionPreference = 'Stop'

# CloseMainWindow は非表示の Window を探せないため、試験が起動した Editor のみを列挙対象にする
$editor = Get-CimInstance Win32_Process -Filter "ProcessId = $EditorProcessId"
if ($editor.Name -ne 'CueEditorHost.exe' -or
    $editor.CommandLine -notmatch "(?:^|\s)--mcp-(?:session|control)\s+$Session(?:\s|$)") {
    throw 'Unknown test editor'
}

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class TestEditorWindow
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

    public static bool Close(uint processId)
    {
        const uint WM_CLOSE = 0x0010;
        bool sent = false;
        EnumWindows((window, context) =>
        {
            GetWindowThreadProcessId(window, out uint owner);
            if (owner != processId)
            {
                return true;
            }
            var name = new StringBuilder(256);
            GetClassName(window, name, name.Capacity);
            if (!name.ToString().StartsWith("CueEngineWindow_", StringComparison.Ordinal))
            {
                return true;
            }
            sent = PostMessage(window, WM_CLOSE, IntPtr.Zero, IntPtr.Zero);
            return !sent;
        }, IntPtr.Zero);
        return sent;
    }
}
'@
if (![TestEditorWindow]::Close($EditorProcessId)) {
    throw 'Editor window not found'
}

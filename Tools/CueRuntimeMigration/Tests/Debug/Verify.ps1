#requires -Version 7.4
param(
    [string]$EngineBuild,
    [string]$Cdb = "${env:ProgramFiles(x86)}\Windows Kits\10\Debuggers\x64\cdb.exe"
)

$ErrorActionPreference = 'Stop'
$tests = Split-Path $PSScriptRoot -Parent
$engine = [IO.Path]::GetFullPath((Join-Path $tests '../../..'))
if (!$EngineBuild) {
    $EngineBuild = Join-Path $engine 'out/build/windows-vs2026'
}
$EngineBuild = (Resolve-Path -LiteralPath $EngineBuild).Path
$debugger = (Resolve-Path -LiteralPath $Cdb).Path
$source = Join-Path $engine 'Engine/Source/CueRuntime/Compiler/Tests/Callback.cs'
$sourceLines = [IO.File]::ReadAllLines($source)
if ($sourceLines[17].Trim() -cne 'counter += weight;' -or
    $sourceLines[20].Trim() -cne 'throw new Exception("callback limit");') {
    throw 'Callback.cs changed. Review the line numbers and the exception expectation in CallbackTests.cpp.'
}

# 毎回別のディレクトリで変換とビルドを行う。実行済みの Editor や Visual Studio には接続しない
$workspace = Join-Path $engine ("out/rt-call-debug-" + [guid]::NewGuid().ToString("N"))
$binary = Join-Path $workspace 'Debug'
$exe = Join-Path $binary 'Callback.exe'
$log = Join-Path $workspace 'Session.log'
Write-Output "Debugger log $log"
& cmake -S $tests -B $workspace -G 'Visual Studio 18 2026' -A x64 "-DengineBuild=$EngineBuild"
if ($LASTEXITCODE) {
    throw 'Debug test configure failed'
}
& cmake --build $workspace --config Debug --target Callback --parallel 2
if ($LASTEXITCODE) {
    throw 'Debug test build failed'
}
foreach ($path in @($exe, "$binary/Callback.pdb", "$workspace/Callback.cpp")) {
    if (!(Test-Path -LiteralPath $path -PathType Leaf)) {
        throw "Missing debug artifact $path"
    }
}

# ブレークポイントは生成された .cpp の番号でなく元の C# ファイル名と行から解決する
# 例外を観測した後は gn で通常の処理へ戻し、テスト側で診断文の一致を確認してから終了する
$commands = @(
    '.reload /f Callback.exe'
    'bp `Callback!Callback.cs:18`'
    'bp `Callback!Callback.cs:21`'
    'g'
    '.echo CUE_HIT_UPDATE'
    'k 3'
    'g'
    '.echo CUE_HIT_THROW'
    'k 3'
    'sxe eh'
    'g'
    '.echo CUE_EXCEPTION'
    '.exr -1'
    'k 8'
    'sxe epr'
    'gn'
    '.lastevent'
    'q'
) -join '; '

$start = [Diagnostics.ProcessStartInfo]::new()
$start.FileName = $debugger
$start.WorkingDirectory = $binary
$start.UseShellExecute = $false
$start.CreateNoWindow = $true
$start.WindowStyle = 'Hidden'
$start.RedirectStandardInput = $true
$start.RedirectStandardOutput = $true
$start.RedirectStandardError = $true
foreach ($item in @('-lines', '-y', $binary, '-srcpath', (Split-Path $source -Parent), '-c', $commands, $exe)) {
    $start.ArgumentList.Add($item)
}
$process = [Diagnostics.Process]::Start($start)
try {
    $process.StandardInput.Close()
    $output = $process.StandardOutput.ReadToEndAsync()
    $errors = $process.StandardError.ReadToEndAsync()
    $finished = $process.WaitForExit(45000)
    if (!$finished) {
        $process.Kill($true)
        $process.WaitForExit()
    }
    $session = $output.Result + $errors.Result
    [IO.File]::WriteAllText($log, $session)
    if (!$finished -or $process.ExitCode -ne 0) {
        throw "CDB failed or timed out. See $log"
    }
}
finally {
    if (!$process.HasExited) {
        # この試験の CDB とその子だけを回収し、停止状態の検証用プロセスを残さない
        $process.Kill($true)
        $process.WaitForExit()
    }
    $process.Dispose()
}

# 初期コマンドのエコーや PDB の行情報だけでは合格にしない。停止と再開の順序も確認する
$patterns = @(
    '^Breakpoint 0 hit\s*$'
    '^CUE_HIT_UPDATE\s*$'
    'Generated_Callback::update[^\r\n]*[\\/]Callback\.cs @ 18\]'
    '^Breakpoint 1 hit\s*$'
    '^CUE_HIT_THROW\s*$'
    'Generated_Callback::update[^\r\n]*[\\/]Callback\.cs @ 21\]'
    'C\+\+ EH exception - code e06d7363 \(first chance\)'
    '^CUE_EXCEPTION\s*$'
    'ExceptionCode:\s+e06d7363'
    'Generated_Callback::update[^\r\n]*[\\/]Callback\.cs @ 21\]'
    '^Last event: .*Exit process .*code 0\s*$'
)
$cursor = 0
foreach ($pattern in $patterns) {
    $match = [regex]::new($pattern, [Text.RegularExpressions.RegexOptions]::Multiline).Match($session, $cursor)
    if (!$match.Success) {
        throw "Missing stop or continuation $pattern. See $log"
    }
    $cursor = $match.Index + $match.Length
}
Write-Output 'PASS Callback.cs breakpoint 18 -> breakpoint 21 -> C++ first chance at 21 -> caught by script test -> exit 0'

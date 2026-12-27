#requires -Version 7.4
<#
.SYNOPSIS
Visual Studio と CuePlayHost の自動アタッチ、C# の例外中断、停止後の再接続を検証する。
.DESCRIPTION
Visual Studio 2026 と既存 Debug ビルドの CueScriptDebugPlayTests、VisualStudioBridge、
CuePlayHost、Cue.Script.lib、Cue.ScriptData.lib が必要。Editor 画面は操作しない。
新規フォルダー内の VS とテスト用 Play 子だけを使用し、例外設定は試験用 .suo 内で復元する。
同じ Game DLL を使用し、Script の分岐を切り替えるため Scene の isRotating だけを変更する。
出力は verification.log、Throw.out、Throw.err、Recover.out、Recover.err に記録する。
.EXAMPLE
pwsh -NoProfile -File scripts/verify_vs_debug_play.ps1 -OutputRoot D:/CueEngineArchive/M26-295-301/vs/new-run
#>
param(
    [Parameter(Mandatory)][string]$OutputRoot,
    [string]$EngineBuild,
    [switch]$PrepareOnly
)

# Debug SDK の成果物を借用する。検証用 Game は独立したディレクトリで生成し、本体を構成し直さない
$ErrorActionPreference = 'Stop'
$engine = Split-Path $PSScriptRoot -Parent
if (!$EngineBuild) {
    $EngineBuild = Join-Path $engine 'out/build/windows-vs2026'
}
$build = (Resolve-Path -LiteralPath $EngineBuild).Path
$runner = (Resolve-Path -LiteralPath "$build/Engine/Tests/Debug/CueScriptDebugPlayTests.exe").Path
$hostExe = (Resolve-Path -LiteralPath "$build/bin/Debug/CuePlayHost.exe").Path
$bridge = (Resolve-Path -LiteralPath "$build/bin/Debug/VisualStudioBridge.exe").Path
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$devenv = (Resolve-Path -LiteralPath "$vs/Common7/IDE/devenv.exe").Path
$local = [IO.Path]::GetFullPath($OutputRoot)
if (Test-Path -LiteralPath $local) {
    throw "Select a new directory for the dedicated project. $local already exists."
}
$workspace = [IO.Directory]::CreateDirectory("$local/Assets").FullName
$source = [IO.Directory]::CreateDirectory("$workspace/Source").FullName
$code = Join-Path $source 'RotateCube.cs'
$game = "$local/VS297Game.dll"
$module = "$local/ScriptModule.cpp"
$script = "$local/Script_RotateCubeBehaviour.cpp"
$sample = "$engine/Samples/RotateCube"
$fixture = Get-Content -Raw -LiteralPath "$engine/Tools/CueRuntimeMigration/Tests/Debug/README.md"
$body = [regex]::Match($fixture, '(?s)```csharp\r?\n(.+?)\r?\n```').Groups[1].Value
if (($body -split '\r?\n')[24].Trim() -cne 'throw new Exception("VS281 controlled exception");') {
    throw 'Review the C# exception source and its line number.'
}
Set-Content -LiteralPath $code -Value $body -Encoding utf8
# Visual Studio からはこのファイルだけを参照する。自動構成が走っても Engine のビルドへ接続しない
Set-Content -LiteralPath "$workspace/CMakeLists.txt" -Value @'
cmake_minimum_required(VERSION 3.24)
project(VS297 LANGUAGES NONE)
add_custom_target(Verify SOURCES Source/RotateCube.cs)
'@
Set-Content -LiteralPath $module -Value @'
#include <Script/ModuleEntry.h>
::cue::ScriptRegistration CueScriptRegister_RotateCubeBehaviour();
CUE_DEFINE_SCRIPT_MODULE(CueScriptRegister_RotateCubeBehaviour())
'@
Copy-Item -LiteralPath "$sample/Source/ScriptSources.cueide" -Destination $source
# 例外の発生条件だけを変更して同じ DLL と PDB の再接続を検証する
$scene = Get-Content -LiteralPath "$sample/Content/Scenes/RotateCube.cuescene" -Raw
if (!$scene.Contains('property.isRotating=boolean:true')) {
    throw 'RotateCube scene schema changed'
}
Set-Content -LiteralPath "$local/Throw.cuescene" -Value $scene
Set-Content -LiteralPath "$local/Recover.cuescene" -Value $scene.Replace('property.isRotating=boolean:true', 'property.isRotating=boolean:false')
& pwsh -NoProfile -File "$engine/Engine/Source/CueRuntime/Compiler/Compile.ps1" -Source $code -Output $script -TypeId sample.RotateCube -Registration RotateCubeBehaviour
if ($LASTEXITCODE) {
    throw 'CueRuntime compiler failed'
}
$include = foreach ($name in 'Script', 'ScriptData', 'Math', 'Foundation', 'CueRuntime') {
    '/I"' + "$engine/Engine/Source/$name/Public" + '"'
}
$libraries = foreach ($name in 'Script', 'ScriptData') {
    '"' + "$build/Engine/Source/$name/Debug/Cue.$name.lib" + '"'
}
$flags = @('/nologo', '/LD', '/MDd', '/utf-8', '/EHsc', '/std:c++20', '/permissive-', '/Z7', '/Od', '/DCUE_SCRIPT_CONFIGURATION=1')
$flags += $include + @('Script_RotateCubeBehaviour.cpp', 'ScriptModule.cpp') + $libraries
$flags += @('/link', '/DEBUG:FULL', '/INCREMENTAL:NO', '/OUT:VS297Game.dll', '/PDB:VS297Game.pdb')
Set-Content -LiteralPath "$local/compile.rsp" -Value ($flags -join ' ') -Encoding utf8
Push-Location -LiteralPath $local
try {
    & cmd.exe /d /s /c ('call "' + $vs + '\VC\Auxiliary\Build\vcvars64.bat" && cl.exe @compile.rsp')
    if ($LASTEXITCODE) {
        throw 'Standalone game DLL build failed'
    }
} finally {
    Pop-Location
}
if (!(Test-Path -LiteralPath $game) -or !(Test-Path -LiteralPath "$local/VS297Game.pdb")) {
    throw 'Missing game DLL or PDB'
}
if ($PrepareOnly) {
    Write-Output "Prepared $game"
    return
}

# 既存の VS を候補にせず、この試験が新規起動した PID だけを DTE と照合する
$interop = Join-Path $vs 'Common7/IDE/PublicAssemblies/Microsoft.VisualStudio.Interop.dll'
$null = [Reflection.Assembly]::LoadFrom($interop)
$references = @($interop) + (Get-ChildItem -LiteralPath "$PSHOME/ref" -Filter '*.dll' -File).FullName
Add-Type -ReferencedAssemblies $references -TypeDefinition @'
using System;
using EnvDTE90;
public sealed class TestBreakOnError : IDisposable
{
    // IDispatch の既定 Debugger には ExceptionGroups が公開されないため Debugger3 を取得する
    private readonly ExceptionSettings group;
    private readonly ExceptionSetting setting;
    public string Name => group.Name + " / " + setting.Name;
    public TestBreakOnError(object debugger)
    {
        var groups = ((Debugger3)debugger).ExceptionGroups;
        if (groups == null) throw new InvalidOperationException("Null exception groups");
        for (int index = 1; index <= groups.Count; index++)
        {
            var candidate = groups.Item(index);
            if (!candidate.Name.Contains("C++")) continue;
            group = candidate;
            setting = candidate.NewException("cue::Error", 0);
            group.SetBreakWhenThrown(true, setting);
            if (!setting.BreakWhenThrown) throw new InvalidOperationException("Break setting refused");
            return;
        }
        throw new InvalidOperationException("No C++ exception group out of " + groups.Count);
    }
    public void Dispose()
    {
        group.SetBreakWhenThrown(false, setting);
        group.Remove("cue::Error");
    }
}
'@
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
public static class TestWorkspaceDte
{
    [DllImport("ole32.dll")]
    private static extern int GetRunningObjectTable(int reserved, out IRunningObjectTable table);
    [DllImport("ole32.dll")]
    private static extern int CreateBindCtx(int reserved, out IBindCtx context);
    public static object Find(int process)
    {
        Marshal.ThrowExceptionForHR(GetRunningObjectTable(0, out var table));
        Marshal.ThrowExceptionForHR(CreateBindCtx(0, out var context));
        table.EnumRunning(out var enumerator);
        var item = new IMoniker[1];
        while (enumerator.Next(1, item, IntPtr.Zero) == 0)
        {
            try
            {
                item[0].GetDisplayName(context, null, out var name);
                if (name.TrimStart('!').StartsWith("VisualStudio.DTE.", StringComparison.OrdinalIgnoreCase)
                    && name.EndsWith(":" + process, StringComparison.Ordinal))
                {
                    table.GetObject(item[0], out var result);
                    return result;
                }
            }
            catch (COMException) {}
            catch (UnauthorizedAccessException) {}
        }
        return null;
    }
}
'@

function Write-VsEvidence([string]$Text) {
    Write-Output $Text
    Add-Content -LiteralPath "$local/verification.log" -Value $Text
}
function Wait-VsCondition([string]$Stage, [scriptblock]$Check, [int]$Seconds = 60) {
    $until = [DateTime]::UtcNow.AddSeconds($Seconds)
    do {
        if ($ide.HasExited) {
            throw "Dedicated VS exited before $Stage"
        }
        try {
            if (& $Check) {
                return
            }
        } catch [Runtime.InteropServices.COMException] {
            if ($_.Exception.HResult -notin -2147418111, -2147417846) {
                throw
            }
        }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $until)
    Write-VsEvidence "Timed out at $Stage, mode $($dte.Debugger.CurrentMode), caption $($dte.MainWindow.Caption), current file $($dte.ActiveDocument.FullName), line $($dte.ActiveDocument.Selection.ActivePoint.Line)"
    throw "Timed out at $Stage"
}
function Wait-VsBreak([int]$Line) {
    Wait-VsCondition "line $Line" {
        if ($test.HasExited) {
            throw (Get-Content -Raw "$log.err")
        }
        $dte.Debugger.CurrentMode -eq 2 -and $dte.ActiveDocument.FullName -eq $code -and
            $dte.ActiveDocument.Selection.ActivePoint.Line -eq $Line
    }
    $trace = Get-Content -LiteralPath "$log.out" -Raw
    if ($trace -notmatch 'Waiting for Visual Studio: Play PID (\d+)' -or
        $dte.Debugger.CurrentProcess.ProcessID -ne [int]$Matches[1] -or
        $trace -notmatch "Visual Studio attached: IDE PID $($ide.Id)\b") {
        throw "Unexpected Visual Studio target at $Line"
    }
    Write-VsEvidence "VS $($ide.Id), Play $($dte.Debugger.CurrentProcess.ProcessID), $($dte.Debugger.CurrentStackFrame.FunctionName), RotateCube.cs:$Line"
}

function Invoke-VsPlay([string]$Case) {
    $log = Join-Path $local $Case
    $breakpoint = $dte.Debugger.Breakpoints.Add('', $code, 15).Item(1)
    $test = Start-Process -FilePath $runner -WindowStyle Hidden -PassThru -WorkingDirectory $local -ArgumentList @(
        '--vs-attach', ('"' + $hostExe + '"'), ('"' + $game + '"'), ('"' + $local + '\' + $Case + '.cuescene"'),
        ('"' + $bridge + '"'), ('"' + $workspace + '"')
    ) -RedirectStandardOutput "$log.out" -RedirectStandardError "$log.err"
    try {
        Wait-VsBreak 15
        $breakpoint.Delete()
        $dte.Debugger.StepOver($false)
        Wait-VsBreak 16
        if ($Case -eq 'Throw') {
            # 専用の .suo に限り cue::Error を一時登録し、通常のブレークポイントは残さず検査する
            if ($dte.Debugger.Breakpoints.Count) {
                throw 'Unexpected source breakpoint'
            }
            $setting = $null
            $fallback = $null
            try {
                $setting = [TestBreakOnError]::new($dte.Debugger)
                Write-VsEvidence "Break on throw $($setting.Name), breakpoints $($dte.Debugger.Breakpoints.Count)"
            } catch {
                # 送出時中断が使えない場合も、行対応と再接続まで調べた後に失敗を返す
                $script:settingError = $_.Exception.GetBaseException().Message
                Write-VsEvidence "Could not enable exception setting: $script:settingError"
                $fallback = $dte.Debugger.Breakpoints.Add('', $code, 25).Item(1)
            }
            try {
                $dte.Debugger.Go($false)
                Wait-VsBreak 25
                $count = $dte.Debugger.GetExpression('this->m_count', $false, 2000)
                Write-VsEvidence "Throw m_count=$($count.Value)"
            } finally {
                if ($setting) {
                    $setting.Dispose()
                } elseif ($fallback) {
                    $fallback.Delete()
                }
            }
        }
        $dte.Debugger.Go($false)
        Wait-VsCondition "completion $Case" { $test.HasExited -and $dte.Debugger.CurrentMode -eq 1 }
        $diagnostic = (Get-Content -Raw -LiteralPath "$log.err")
        if ($Case -eq 'Throw') {
            if ($test.ExitCode -eq 0 -or $diagnostic -notmatch 'RotateCube.cs\(25\).*VS281 controlled exception') {
                throw "Unexpected throw result $diagnostic"
            }
            Write-VsEvidence $diagnostic
        } elseif ($test.ExitCode -ne 0 -or (Get-Content -Raw -LiteralPath "$log.out") -notmatch 'Debug Play completed normally') {
            throw "Restart failed $diagnostic"
        } else {
            Write-VsEvidence 'Restarted, attached and stopped normally'
        }
    } finally {
        if (!$test.HasExited) {
            # 検証用の Runner だけを終了する。既存 IDE と Play Host は対象外
            $test.Kill()
            $null = $test.WaitForExit(4000)
        }
        $test.Dispose()
    }
}

$ide = Start-Process -FilePath $devenv -WorkingDirectory $local -ArgumentList ('"' + $workspace + '"') -WindowStyle Hidden -PassThru
Write-VsEvidence "Dedicated VS $($ide.Id) workspace $workspace"
try {
    Wait-VsCondition 'new DTE' { $null -ne [TestWorkspaceDte]::Find($ide.Id) } 85
    $dte = [TestWorkspaceDte]::Find($ide.Id)
    Wait-VsCondition 'workspace' { (Test-Path -LiteralPath "$workspace/.vs") -and $null -ne $dte.ItemOperations } 25
    Write-VsEvidence "VS version $($dte.Version), mode $($dte.Debugger.CurrentMode), workspace $($dte.MainWindow.Caption)"
    $opened = $dte.ItemOperations.OpenFile($code, '{00000000-0000-0000-0000-000000000000}')
    $opened.Activate()
    Wait-VsCondition 'dedicated document' { $dte.ActiveDocument.FullName -eq $code } 15
    Write-VsEvidence "Document $($dte.ActiveDocument.FullName)"
    Invoke-VsPlay 'Throw'
    Invoke-VsPlay 'Recover'
    if ($script:settingError) {
        throw $script:settingError
    }
} finally {
    if ($dte -and !$ide.HasExited) {
        $dte.Quit()
        $null = $ide.WaitForExit(15000)
    }
    $ide.Dispose()
}

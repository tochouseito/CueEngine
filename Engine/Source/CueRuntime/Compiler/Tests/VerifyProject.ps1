#requires -Version 7.4
$ErrorActionPreference = 'Stop'
$source = Join-Path $PSScriptRoot '../../../../Tests/Script/Project'
$temp = New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ("CueProject-" + [guid]::NewGuid().ToString('N')))
try {
    Copy-Item -LiteralPath "$source/Battle.cs", "$source/Observer.cs", "$source/ScriptSources.cueide" -Destination $temp
    $map = "$temp/ScriptSources.cueide"
    $out = "$temp/generated"
    & "$PSScriptRoot/../Compile.ps1" -SourceMap $map -Output $out
    $contract = (Resolve-Path "$PSScriptRoot/../Contract.cs").Path
    function Convert-Project { [CueRuntime.Compiler]::CompileProject($map, $out, $contract) }
    $observer = "$out/Script_Observer.cpp"
    $battle = "$out/Script_Battle.cpp"
    $original = [IO.File]::ReadAllText("$temp/Battle.cs")
    $caller = [IO.File]::ReadAllText("$temp/Observer.cs")
    $old = [datetime]::UtcNow.AddMinutes(-1)
    [IO.File]::SetLastWriteTimeUtc($observer, $old)
    [IO.File]::SetLastWriteTimeUtc($battle, $old)
    Convert-Project
    if ([IO.File]::GetLastWriteTimeUtc($observer) -ne $old -or [IO.File]::GetLastWriteTimeUtc($battle) -ne $old) {
        throw 'unnecessary generation'
    }
    [IO.File]::WriteAllText("$temp/Battle.cs", $original.Replace('power - defense', 'power - defense + 1'))
    Convert-Project
    if ([IO.File]::GetLastWriteTimeUtc($observer) -ne $old -or [IO.File]::GetLastWriteTimeUtc($battle) -eq $old) {
        throw 'an implementation-only change propagated to a caller'
    }
    $before = (Get-FileHash $battle).Hash
    $other = (Get-FileHash $observer).Hash
    [IO.File]::WriteAllText("$temp/Battle.cs", $original)
    foreach ($change in @(
        @('class Observer', 'class Battle', 'CS0101'),
        @('sealed class Observer : Behaviour', 'class Observer : Observer', 'CS0146'),
        @('source.Damage', 'source.Missing', 'CS1061'),
        @('int damage;', 'int damage; private Missing target;', 'CS0246'),
        @('damage = 0;', 'do { damage = 0; } while (false);', 'Observer.cs\([0-9]+'),
        @('damage = 0;', '{ int temp = 0; } damage = temp;', 'CS0103')
    )) {
        [IO.File]::WriteAllText("$temp/Observer.cs", $caller.Replace($change[0], $change[1]))
        $failure = ''
        try { Convert-Project } catch { $failure = $_.Exception.GetBaseException().Message }
        if ($failure -notmatch $change[2] -or $failure -notmatch '\.cs\([0-9]+' -or
            (Get-FileHash $battle).Hash -ne $before -or (Get-FileHash $observer).Hash -ne $other) {
            throw ("diagnostic or rollback: " + $change[2] + " " + $failure)
        }
    }
    [IO.File]::WriteAllText("$temp/Observer.cs", $caller)
    [IO.File]::WriteAllText("$temp/Battle.cs", $original.Replace('public int Damage', 'public int Revision() => 1; public int Damage'))
    Convert-Project
    if ((Get-FileHash $observer).Hash -eq $other -or [IO.File]::ReadAllText($observer) -notmatch 'helper_Revision') {
        throw 'contract change did not propagate'
    }
    'PASS project analysis, incremental generation, diagnostic positions and rollback'
} finally {
    # この試験が作成した一時ディレクトリだけを除去する
    if ($temp.Parent.FullName -eq [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath()) -and
        $temp.Name -match '^CueProject-[a-f0-9]{32}$') {
        Remove-Item -LiteralPath $temp.FullName -Force -Recurse
    }
}

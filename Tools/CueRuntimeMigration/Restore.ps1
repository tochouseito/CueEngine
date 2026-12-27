#requires -Version 7.4
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Backup,
    [Parameter(Mandatory)][string]$Destination
)

. (Join-Path $PSScriptRoot 'Common.ps1')
$Backup = Resolve-RealPath $Backup
$Destination = Resolve-NewDirectory $Destination
Assert-IndependentPaths $Backup $Destination
$base = Resolve-RealPath (Join-Path $Backup 'Project')
$manifest = [IO.File]::ReadAllText((Resolve-RealPath (Join-Path $Backup 'Backup.json')), $encoding) | ConvertFrom-Json -Depth 10
if ($manifest.Version -ne 1 -or $manifest.Descriptor -cnotmatch '^[^/\\]+[.]cueproj$') {
    throw 'Unknown backup format'
}
# 実在するファイルを起点に全件照合し、マニフェストの記載からコピー元のパスを構築しない
$actual = @(Get-ProjectEntries $base $base $false)
if ($actual.Count -ne $manifest.Files.Count) {
    throw 'Backup entry count mismatch'
}
$expected = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
foreach ($entry in $manifest.Files) {
    $expected.Add($entry.Path, $entry.Hash)
}
if (!$expected.ContainsKey($manifest.Descriptor)) {
    throw 'Project file missing'
}
foreach ($entry in $actual) {
    if (!$expected.ContainsKey($entry.Path) -or $entry.Hash -cne $expected[$entry.Path]) {
        throw "Backup content mismatch: $($entry.Path)"
    }
}
Publish-ProjectCopy $Destination {
    param($staging)
    Copy-ProjectEntries $base $staging $actual
}
Write-Output (Join-Path $Destination $manifest.Descriptor)

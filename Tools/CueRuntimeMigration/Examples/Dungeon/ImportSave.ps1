#requires -Version 7.4
[CmdletBinding(SupportsShouldProcess)]
param(
    [Parameter(Mandatory)][string]$Project,
    [Parameter(Mandatory)][ValidateSet('Play','Product')][string]$Domain,
    [switch]$Exhibition,
    [string]$DataRoot = [Environment]::GetFolderPath('LocalApplicationData')
)

$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/../../Common.ps1"
$settings = Read-CueSettings (Resolve-RealPath $Project)
if ($settings.gameTarget -cne 'CueGame_Dungeon' -or $settings.scriptMode -cne 'cue-runtime' -or
    $settings.projectId -cnotmatch '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$') {
    throw 'Select the migrated Dungeon project'
}
$base = Resolve-RealPath $DataRoot
$source = if ($Exhibition) { 'Dungeon/Exhibition' } else { 'Dungeon' }
$prefix = if ($Domain -eq 'Play') { 'CuePlaySaves' } else { 'CueSaves' }
$slot = if ($Exhibition) { 2 } else { 0 }
$copies = @()
foreach ($item in 'campaign.txt', 'audio.txt') {
    $file = Join-Path $base "$source/$item"
    $target = Join-Path $base "$prefix/$($settings.projectId)/$slot.cuesave"
    ++$slot
    if (![IO.File]::Exists($file)) { continue }
    $path = Resolve-RealPath $file
    $limit = if ($item -eq 'campaign.txt') { 256 } else { 96 }
    if ((Get-Item -LiteralPath $path).Length -ge $limit -or (Test-Path -LiteralPath $target)) {
        throw "Check legacy save size and destination. Existing slots are never replaced: $target"
    }
    $copies += [pscustomobject]@{ Source=$path; Target=$target }
}
if (!$copies.Count) { throw 'No legacy saves found' }
foreach ($copy in $copies) {
    if ($PSCmdlet.ShouldProcess($copy.Target, 'Copy legacy save')) {
        # 保存先の途中にリンクがある場合も拒否する
        foreach ($directory in @((Join-Path $base $prefix), (Split-Path $copy.Target))) {
            [void][IO.Directory]::CreateDirectory($directory)
            [void](Resolve-RealPath $directory)
        }
        [IO.File]::Copy($copy.Source, $copy.Target, $false)
        $copy.Target
    }
}

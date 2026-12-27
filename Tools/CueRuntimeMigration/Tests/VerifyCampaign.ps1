#requires -Version 7.4
param(
    [Parameter(Mandatory)][string]$Before,
    [Parameter(Mandatory)][string]$After,
    [Parameter(Mandatory)][string]$Probe,
    [Parameter(Mandatory)][string]$Editor,
    [Parameter(Mandatory)][string]$Output,
    [ValidateSet('Debug', 'Development', 'Release')][string]$Configuration = 'Development',
    [switch]$SkipDebugPlay
)

. "$PSScriptRoot/../Common.ps1"
$root = Resolve-NewDirectory $Output
$beforeProject = Resolve-RealPath $Before
$afterProject = Resolve-RealPath $After
$client = Resolve-RealPath $Probe
$hostFolder = Resolve-RealPath $Editor
Assert-IndependentPaths $beforeProject $root
Assert-IndependentPaths $afterProject $root
$null = New-Item -ItemType Directory -Path $root

# Editor と同じ経路を通す。ID は毎回発行し、既存の Project のスロットは開かない
function Invoke-DungeonPlay([string]$Label, [string]$Scenario = 'campaign', [switch]$Original, [switch]$DebugPlay) {
    $project = if ($Original) { $beforeProject } else { $afterProject }
    $mode = if ($DebugPlay) { 'debug' } else { 'play' }
    $config = if ($DebugPlay) { 'Debug' } else { $Configuration }
    $id = [guid]::NewGuid().ToString('D')
    $profile = Join-Path $root $Label
    $slots = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) "CuePlaySaves/$id"
    if (Test-Path -LiteralPath $slots) { throw 'Play profile already exists' }
    $save = if ($Original) { "$profile/Dungeon/campaign.txt" } else { "$slots/0.cuesave" }
    if ($Scenario -ne 'campaign') {
        $null = New-Item -ItemType Directory -Path $slots
        if ($Scenario -eq 'resume') {
            [IO.File]::Copy("$root/Before/bronze.txt", $save)
            [IO.File]::WriteAllText("$slots/1.cuesave", "75 42 60" + [char]10, $encoding)
        } else {
            $row = if ($Scenario -eq 'legacy') { '1 2 25 1 1 0' } else { '1 2 25 1 0 1' }
            [IO.File]::WriteAllText($save, $row + [char]10, $encoding)
        }
        $hash = (Get-FileHash -LiteralPath $save).Hash
    }
    Write-Host "$Label ($config) $save"
    $log = "$profile.log"
    & $client $profile $project $hostFolder $id $config $mode $save $Scenario *> $log
    if ($LASTEXITCODE) {
        Get-Content -Encoding UTF8 -LiteralPath $log -Tail 18 | Out-Host
        throw "Campaign failed: $Label"
    }
    if ($Scenario -ne 'campaign' -and (Get-FileHash -LiteralPath $save).Hash -cne $hash) {
        throw "Loading changed the checkpoint: $Label"
    }
    # 自分で作ったスロットだけを結果へ退避する。想定していないファイルは変更しない
    if (!$Original) {
        [IO.File]::Move($save, "$profile/0.cuesave")
        if ($Scenario -eq 'resume') { [IO.File]::Move("$slots/1.cuesave", "$profile/1.cuesave") }
        if ([IO.Directory]::Exists($slots) -and !(Get-ChildItem -LiteralPath $slots -Force)) {
            [IO.Directory]::Delete($slots, $false)
        }
    }
    $progress = @(Get-Content -Encoding UTF8 -LiteralPath $log | Where-Object { $_ -match '^LOG .*\] Dungeon(Title|Run)\.' } |
        ForEach-Object { $_ -replace '^LOG .*\] ', '' })
    $progress | Set-Content -LiteralPath "$profile/events.txt" -Encoding utf8NoBOM
    Get-Content -Encoding UTF8 -LiteralPath $log | Where-Object { $_ -match '^(METRIC|PASS)' } | Write-Host
    if ($Scenario -eq 'campaign') {
        if ($progress.Count -ne 25) { throw "Unexpected number of actions in $Label" }
        if (!$Original) {
            foreach ($file in 'events.txt', 'bronze.txt', 'lower.txt', 'citadel.txt') {
                if ((Get-FileHash -LiteralPath "$root/Before/$file").Hash -cne (Get-FileHash -LiteralPath "$profile/$file").Hash) {
                    throw "$Label differs from M26 in $file"
                }
            }
        }
    }
}

Invoke-DungeonPlay 'Before' -Original
Invoke-DungeonPlay 'After'
if (!$SkipDebugPlay) { Invoke-DungeonPlay 'DebugPlay' -DebugPlay }
Invoke-DungeonPlay 'Resume' 'resume'
Invoke-DungeonPlay 'Legacy' 'legacy'
Invoke-DungeonPlay 'Invalid' 'invalid'
Write-Output "PASS Dungeon campaign $root"

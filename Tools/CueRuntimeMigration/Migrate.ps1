#requires -Version 7.4
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Project,
    [string]$Destination,
    [string]$Backup,
    [string]$Scripts,
    [switch]$ReplaceNativeSources,
    [switch]$ScriptOnly,
    [string]$TargetEngineVersion
)

. (Join-Path $PSScriptRoot 'Common.ps1')
$engine = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
$compiler = Join-Path $engine 'Engine/Source/CueRuntime/Compiler'
$descriptor = Resolve-RealPath $Project
$base = [IO.Path]::GetDirectoryName($descriptor)
$projectName = [IO.Path]::GetFileName($descriptor)
if (!$projectName.EndsWith('.cueproj') -or !$base -or $base -eq [IO.Path]::GetPathRoot($base)) {
    throw 'Select a .cueproj in a dedicated project folder'
}
$config = Read-CueSettings $descriptor
if ($TargetEngineVersion -and ($config.formatVersion -cne '2' -or
    !$config.Contains('engineVersion') -or
    $TargetEngineVersion -cne (Get-Content -LiteralPath "$engine/Engine/Version.json" -Raw | ConvertFrom-Json).version)) {
    throw 'Only a versioned project targeting the current local SDK can be retargeted'
}
if ($config['formatVersion'] -cnotin '1', '2' -or ($config.Contains('scriptMode') -and $config['scriptMode'] -cne 'native-cpp')) {
    throw 'Expected a native-cpp or legacy project'
}
$source = Resolve-RealPath (Join-ProjectPath $base $config.sourceRoot)
$content = Resolve-RealPath (Join-ProjectPath $base $config.contentRoot)
if (![IO.Directory]::Exists($source) -or ![IO.Directory]::Exists($content) -or
    $config.sourceRoot -match '^(\.git|\.vs|Build|Intermediate)(/|$)' -or
    $config.contentRoot -match '^(\.git|\.vs|Build|Intermediate)(/|$)') {
    throw 'Invalid project source or content root'
}
$mapPath = Resolve-RealPath (Join-Path $source 'ScriptSources.cueide')
$checkedPaths = @{}
$checkedPaths[$mapPath] = (Get-FileHash -LiteralPath $mapPath).Hash
$checkedPaths[$descriptor] = (Get-FileHash -LiteralPath $descriptor).Hash
$map = Read-CueSettings $mapPath
if ($map.formatVersion -cne '2' -or ($map.Keys | Where-Object { $_ -cnotmatch '^(formatVersion|(script|registration)\.[A-Za-z][A-Za-z0-9_.]{0,127})$' })) {
    throw 'Automatic migration requires ScriptSources.cueide version 2'
}
if ($Scripts) {
    $Scripts = Resolve-RealPath $Scripts
    if (![IO.Directory]::Exists($Scripts)) {
        throw 'Scripts must be a directory'
    }
}

# 同じファイル名でも本文や登録名の異なるゲームをテンプレートとして扱わない。改行コードだけは統一して比較する
$known = @{
    '49D2CB6C773183DC3B58C407AEB847ABB81D8DDC233117F7CBB217C8202E9FE1' = @('sample.RotateCube', 'RotateCubeBehaviour', 'Engine/Source/CueRuntime/Compiler/Tests/RotateCube.cs')
    'F22B353F9150D0F1C641804166917ACDF542C7D7CBCAE7EEC78108E6ABA2E199' = @('sample.RotateCube', 'RotateCubeBehaviour', 'Templates/RotateCube/Source/RotateCube.cs')
    '380230EA53E2DE4603C0EC2675EA73B8BAA0E417D5CC5A35CB991AC7D7A9819C' = @('game.Empty', 'EmptyBehaviour', 'Templates/Empty3D/Source/EmptyBehaviour.cs')
}

# ここは C++ の完全な構文解析ではない。未対応機能の候補だけを示し、独自コードは常に手動確認とする
function Find-ManualApis([string]$Text) {
    $pattern = '\b(?:find_object|find_by_id|with_script|get_script|find_script|get_component|try_component|set_component|get_transform|set_transform|destroy|instantiate|request_asset_async|load_scene|unload_scene|try_save|save_slot|load_slot|remove_slot|play_sound|play_audio|create_ui|set_ui|ui_\w+|set_active|set_visible|update_tick|delta_time|game_object_ref|game_object|set_property|set_display_settings|find_by_name|try_object|subscribe_\w+|request_\w+|try_\w+|set_\w+|get_\w+|load_\w+|save_\w+|ScriptObjectRef|ScriptSceneRef|ScriptPrefabRef|ScriptAssetRef|TableRef|AudioRef|ItemRow|ItemNameRow|EnemyRow|CUE_ENUM_PROPERTY|CUE_SCRIPT_API)\b'
    [regex]::Matches($Text, $pattern) | ForEach-Object { $_.Value } | Sort-Object -Unique
}

# 完全移行時だけ新しい Source 一式を構成する。既存の CMake や未登録の .cpp はバックアップに残す
$nativeFiles = @()
if ($ScriptOnly) {
    if ($ReplaceNativeSources -or !$Scripts -or $config.gameTarget -cnotmatch '^[A-Za-z_][A-Za-z0-9_]*$') {
        throw 'Script-only migration requires -Scripts without -ReplaceNativeSources'
    }
    $ReplaceNativeSources = $true
} elseif ($ReplaceNativeSources) {
    if (!$Scripts -or $config.gameTarget -cnotmatch '^[A-Za-z_][A-Za-z0-9_]*$') {
        throw 'Full migration requires -Scripts and a valid gameTarget'
    }
    $nativeRoot = Resolve-RealPath (Join-Path $Scripts 'Native')
    $nativeFiles = @(Get-ProjectEntries $nativeRoot $nativeRoot $false)
    foreach ($file in $nativeFiles) {
        if ($file.Path -cnotmatch '^[a-zA-Z0-9_/.-]+$' -or ($file.Hash -and $file.Path -cnotmatch '\.(cpp|h|hpp|inl)$')) {
            throw "Unexpected native helper path: $($file.Path)"
        }
    }
}
$sources = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$symbols = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$work = @()
$report = @()
foreach ($key in $map.Keys) {
    if (!$key.StartsWith('script.', [StringComparison]::Ordinal)) {
        continue
    }
    $id = $key.Substring(7)
    $registration = $map["registration.$id"]
    $relative = $map[$key]
    if ($relative -cnotmatch '\.cpp$' -or $registration -cnotmatch '^[a-zA-Z][a-zA-Z0-9_]*$' -or
        !$sources.Add($relative) -or !$symbols.Add($registration)) {
        throw "Invalid source or registration: $id"
    }
    $native = Resolve-RealPath (Join-ProjectPath $source $relative)
    $checkedPaths[$native] = (Get-FileHash -LiteralPath $native).Hash
    $text = [IO.File]::ReadAllText($native, $encoding)
    $digest = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($encoding.GetBytes($text.ReplaceLineEndings([string][char]10))))
    $cs = [IO.Path]::ChangeExtension($relative, '.cs').Replace('\', '/')
    $supplied = if ($Scripts) { Join-ProjectPath $Scripts $cs }
    $match = $known[$digest]
    $port = $null
    $method = 'manual-required'
    if ($Scripts -and [IO.File]::Exists($supplied)) {
        $port = Resolve-RealPath $supplied
        $method = 'supplied'
    } elseif ($match -and $id -ceq $match[0] -and $registration -ceq $match[1]) {
        $port = Resolve-RealPath (Join-Path $engine $match[2])
        $method = 'known-source'
    }
    $existingCs = Join-ProjectPath $source $cs
    if ($port -and [IO.File]::Exists($existingCs) -and
        (Get-FileHash -LiteralPath (Resolve-RealPath $existingCs)).Hash -cne (Get-FileHash -LiteralPath $port).Hash) {
        throw "A different .cs source already exists: $existingCs"
    }
    $manual = @()
    if ($method -ne 'known-source') {
        $manual = @(Find-ManualApis $text)
    }
    $report += [pscustomobject]@{ TypeId=$id; Registration=$registration; Source=$relative; Target=$cs;
        Method=$method; ApiReview=$manual }
    if ($port) {
        $work += [pscustomobject]@{ TypeId=$id; Registration=$registration; Path=$port; Target=$cs; Source=$relative }
    }
}
if ($map.Count -ne (1 + 2 * $report.Count) -or $report.Count -gt 256) {
    throw 'Unpaired script registrations or oversized source map'
}
$helpers = @()
foreach ($entry in (Get-ProjectEntries $source $source $false)) {
    if ($entry.Path -match '\.(cpp|cc|cxx|hh|hpp|h)$' -and !$sources.Contains($entry.Path)) {
        $helperPath = Join-ProjectPath $source $entry.Path
        $helpers += [pscustomobject]@{ Path=$entry.Path; ApiReview=@(Find-ManualApis ([IO.File]::ReadAllText($helperPath, $encoding))) }
    }
}
$analysis = [pscustomobject]@{ Project=$descriptor; PreviousMode=$config['scriptMode']; EngineVersion=$config['engineVersion'];
    Scripts=$report; OtherNativeFiles=$helpers; NeedsManualPort=($report.Count - $work.Count) }
if (!$Destination -and !$Backup) {
    $analysis | ConvertTo-Json -Depth 6
    return
}
if (!$Backup) {
    throw 'Always specify a new -Backup directory before migration.'
}
if ($Destination -and $analysis.NeedsManualPort -ne 0) {
    $analysis | ConvertTo-Json -Depth 6
    throw 'Supply all remaining hand-ported C# files with -Scripts. Nothing was written.'
}

$Backup = Resolve-NewDirectory $Backup
if ($Destination) {
    $Destination = Resolve-NewDirectory $Destination
    Assert-IndependentPaths $Destination $Backup
}
foreach ($path in @($Destination, $Backup)) {
    if (!$path) {
        continue
    }
    Assert-IndependentPaths $base $path
    if ($Scripts) {
        Assert-IndependentPaths $Scripts $path
    }
}

# 変換が成功した C# のみ採用する。利用者の CMake やゲーム本体はこの段階では実行しない
if (!$Destination) {
    $work = @()
}
$check = [IO.Directory]::CreateTempSubdirectory('CueMigration-').FullName
try {
    $validation = @('formatVersion=2')
    foreach ($item in $work) {
        $script = [IO.File]::ReadAllText($item.Path, $encoding)
        if ($ScriptOnly) {
            # 手動移植例の共通メンバーを組み込み、出力先には単独で編集できる C# だけを渡す
            $script = [regex]::Replace($script, '(?m)^[ \t]*// cue-include ([A-Za-z][A-Za-z0-9_]*\.cs\.inc)[ \t]*\r?$', {
                param($marker)
                $fragment = Resolve-RealPath (Join-ProjectPath $Scripts ('Shared/' + $marker.Groups[1].Value))
                return [IO.File]::ReadAllText($fragment, $encoding)
            })
        }
        $staged = Join-Path $check ($item.Registration + '.cs')
        if ($ScriptOnly) {
            [IO.File]::WriteAllText($staged, $script, $encoding)
        } else {
            [IO.File]::Copy($item.Path, $staged)
        }
        $item | Add-Member -NotePropertyName Bytes -NotePropertyValue ([IO.File]::ReadAllBytes($staged))
        $item | Add-Member -NotePropertyName Hash -NotePropertyValue (Get-FileHash -LiteralPath $staged).Hash
        $validation += "script.$($item.TypeId)=$($item.Registration).cs"
        $validation += "registration.$($item.TypeId)=$($item.Registration)"
    }
    if ($work.Count) {
        $mapFile = Join-Path $check 'ScriptSources.cueide'
        [IO.File]::WriteAllLines($mapFile, [string[]]$validation, $encoding)
        & pwsh -NoProfile -NonInteractive -File (Join-Path $compiler 'Compile.ps1') -SourceMap $mapFile -Output $check
        if ($LASTEXITCODE -ne 0) {
            throw 'C# validation failed: project'
        }
    }
} finally {
    foreach ($item in $work) {
        [IO.File]::Delete((Join-Path $check ($item.Registration + '.cs')))
        [IO.File]::Delete((Join-Path $check ('Script_' + $item.Registration + '.cpp')))
    }
    [IO.File]::Delete((Join-Path $check 'ScriptSources.cueide'))
    [IO.Directory]::Delete($check)
}

$entries = @(Get-ProjectEntries $base $base $true)
foreach ($file in $checkedPaths.Keys) {
    if ((Get-FileHash -LiteralPath $file).Hash -cne $checkedPaths[$file]) {
        throw "Project changed during migration: $file"
    }
}
Publish-ProjectCopy $Backup {
    param($staging)
    Copy-ProjectEntries $base (Join-Path $staging 'Project') $entries
    $manifest = [ordered]@{ Version = 1; Descriptor = $projectName; Files = $entries; Report = $analysis }
    [IO.File]::WriteAllText((Join-Path $staging 'Backup.json'), ($manifest | ConvertTo-Json -Depth 9), $encoding)
}
if (!$Destination) {
    [pscustomobject]@{ Backup=$Backup; Report=$analysis } | ConvertTo-Json -Depth 7
    return
}
Publish-ProjectCopy $Destination {
    param($staging)
    $selected = $entries
    if ($ReplaceNativeSources) {
        $prefix = $config.sourceRoot + '/'
        $selected = @($entries | Where-Object {
            !$_.Path.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase) -or
                ($_.Path -notmatch '\.(cpp|cc|cxx|h|hh|hpp|inl)$' -and $_.Path -ne ($prefix + 'CMakeLists.txt'))
        })
    }
    Copy-ProjectEntries (Join-Path $Backup 'Project') $staging $selected
    $copiedSource = Join-ProjectPath $staging $config.sourceRoot
    if ($ReplaceNativeSources) {
        if (!$ScriptOnly) {
            Copy-ProjectEntries $nativeRoot (Join-Path $copiedSource 'Native') $nativeFiles
        }
        $cmake = @("cue_add_game_scripts($($config.gameTarget))")
        foreach ($file in $nativeFiles) {
            if ($file.Hash -and $file.Path.EndsWith('.cpp', [StringComparison]::Ordinal)) {
                foreach ($suffix in '', '.Static') {
                    $cmake += "target_sources($($config.gameTarget)$suffix PRIVATE Native/$($file.Path))"
                }
            }
        }
        [IO.File]::WriteAllLines((Join-Path $copiedSource 'CMakeLists.txt'), [string[]]$cmake, $encoding)
    }
    $lines = [Collections.Generic.List[string]]::new()
    $lines.Add('formatVersion=2')
    foreach ($item in $work) {
        $file = Join-ProjectPath $copiedSource $item.Target
        if (![IO.File]::Exists($file)) {
            [IO.File]::WriteAllBytes($file, $item.Bytes)
        }
        if ((Get-FileHash -LiteralPath $file).Hash -cne $item.Hash) {
            throw "C# source changed during migration: $($item.Target)"
        }
        $lines.Add("script.$($item.TypeId)=$($item.Target)")
        $lines.Add("registration.$($item.TypeId)=$($item.Registration)")
    }
    [IO.File]::WriteAllLines((Join-Path $copiedSource 'ScriptSources.cueide'), $lines, $encoding)
    $newFile = Join-Path $staging $projectName
    $text = [IO.File]::ReadAllText($newFile, $encoding)
    if ($config.Contains('scriptMode')) {
        $text = $text -creplace '(?m)^[ \t]*scriptMode[ \t]*=[^\r\n]*', 'scriptMode=cue-runtime'
    } else {
        $text = $text.TrimEnd() + [Environment]::NewLine + 'scriptMode=cue-runtime' + [Environment]::NewLine
    }
    # 旧 SDK での復旧用バックアップには変更を加えず、新しいプロジェクトだけ明示指定された版へ向ける
    if ($TargetEngineVersion) {
        $text = $text -creplace '(?m)^[ \t]*engineVersion[ \t]*=[^\r\n]*', "engineVersion=$TargetEngineVersion"
    }
    [IO.File]::WriteAllText($newFile, $text, $encoding)
}
[pscustomobject]@{ Destination=$Destination; Backup=$Backup; Report=$analysis } | ConvertTo-Json -Depth 7

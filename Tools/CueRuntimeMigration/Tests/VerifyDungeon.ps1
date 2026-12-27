#requires -Version 7.4
param(
    [Parameter(Mandatory)][string]$OriginalProject,
    [Parameter(Mandatory)][string]$EngineBuild,
    [Parameter(Mandatory)][string]$LegacyEngineRoot,
    [string]$MigratedProject,
    [string]$WorkRoot,
    [ValidateSet('Debug', 'Development', 'Release')][string]$AppConfig = 'Release',
    [ValidateSet('Debug', 'Development', 'Release')][string]$HostConfig = 'Development',
    [switch]$SkipApp
)

. "$PSScriptRoot/../Common.ps1"
. "$PSScriptRoot/ScriptAbi.ps1"
$engine = Resolve-RealPath (Join-Path $PSScriptRoot '../../..')
# 旧 DLL は比較用の互換 SDK に限定し、現行の Project 検証に例外を設けない
$legacySdk = Resolve-RealPath $LegacyEngineRoot
$hostBuild = Resolve-RealPath $EngineBuild
$parent = if ($WorkRoot) { Resolve-RealPath $WorkRoot } else { Join-Path $engine 'out' }
$work = Join-Path $parent ('CueDungeonCheck-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
$usesSlots = $false
$generator = @('-G', 'Visual Studio 18 2026', '-A', 'x64')
$probeConfig = if ($HostConfig -eq 'Debug') { 'Debug' } else { 'Release' }
$probes = Join-Path $work "Probe/$probeConfig"

# 旧版でビルド済みの DLL は現行 Source と一致しないことがあるため、参照 DLL は作業用コピーで作り直す
function Invoke-DungeonBuild([string]$Name, [string[]]$Options) {
    & cmake @Options *> "$work/$Name.log"
    if ($LASTEXITCODE) {
        Get-Content "$work/$Name.log" -Tail 24 | Out-Host
        throw "Build failed: $Name"
    }
}

function Read-DungeonProject([string]$Path, [string]$Mode, [string]$Extension) {
    $file = Resolve-RealPath $Path
    $root = Split-Path $file
    Assert-IndependentPaths $root $work
    $settings = Read-CueSettings $file
    if ($settings.scriptMode -cne $Mode -or $settings.gameTarget -cne 'CueGame_Dungeon' -or
        $settings.sourceRoot -cne 'Assets/Source' -or $settings.contentRoot -cne 'Assets/Content') {
        throw "Expected Dungeon ($Mode): $file"
    }
    $source = Resolve-RealPath "$root/Assets/Source"
    $content = Resolve-RealPath "$root/Assets/Content"
    $manifest = Read-CueSettings (Resolve-RealPath "$source/ScriptSources.cueide")
    $bindings = foreach ($key in $manifest.Keys) {
        if (!$key.StartsWith('script.', [StringComparison]::Ordinal)) {
            continue
        }
        $id = $key.Substring(7)
        $registration = $manifest["registration.$id"]
        $entry = Resolve-RealPath (Join-ProjectPath $source $manifest[$key])
        if (!$registration -or [IO.Path]::GetExtension($entry) -cne $Extension -or
            [IO.Path]::GetFileNameWithoutExtension($entry) -cne $registration -or
            "game.$registration" -cne $id -or !(Get-Item -LiteralPath $entry).Length) {
            throw "Bad script registration: $key $entry"
        }
        $id
    }
    if ($manifest.formatVersion -cne '2' -or $bindings.Count -ne 8 -or $manifest.Count -ne 17) {
        throw "Incomplete Dungeon script list: $source"
    }

    # Scene と Prefab の ID・順序を含む原本と入力ファイルの取り違えを防ぐ
    $documents = @(Get-ProjectEntries $content $content $true |
        Where-Object { $_.Path -cmatch '\.cue(scene|prefab)$' } | Sort-Object Path)
    if (@($documents.Path -clike '*.cuescene').Count -lt 6 -or
        $documents.Path -cnotcontains 'Prefabs/Enemy.cueprefab' -or
        $documents.Path -cnotcontains $settings.startupScene) {
        throw "Missing Scene or Prefab: $content"
    }
    $ids = @{}
    foreach ($document in $documents) {
        $text = [IO.File]::ReadAllText((Join-ProjectPath $content $document.Path), $encoding)
        if ($text -cnotmatch '(?m)^(?:scene|prefab)Id=([a-f0-9-]{36})\r?$' -or $ids.ContainsKey($Matches[1])) {
            throw "Invalid or duplicate Scene/Prefab ID: $($document.Path)"
        }
        $ids.Add($Matches[1], $document.Path)
    }
    foreach ($document in $documents) {
        $text = [IO.File]::ReadAllText((Join-ProjectPath $content $document.Path), $encoding)
        foreach ($ref in [regex]::Matches($text, '(?m)^(?:prefab\.sourceId=|script\..*\.property\.\w+=(?:scene|prefab):)([a-f0-9-]{36})\r?$')) {
            if (!$ids.ContainsKey($ref.Groups[1].Value)) {
                throw "Unknown Scene/Prefab reference: $($document.Path) $($ref.Value)"
            }
        }
    }
    return [pscustomobject]@{
        Root = $root; Project = $file; Settings = $settings; Source = $source; Content = $content
        Bindings = $bindings; Documents = $documents
        StartupId = @($ids.Keys | Where-Object { $ids[$_] -ceq $settings.startupScene })[0]
        NextId = @($ids.Keys | Where-Object { $ids[$_] -ceq 'Scenes/LowerVault.cuescene' })[0]
    }
}

function New-DungeonReference($Original) {
    $copy = Join-Path $work 'Reference'
    $folder = Join-Path $copy 'Assets/Source'
    [void][IO.Directory]::CreateDirectory($folder)
    $files = @(Get-ProjectEntries $Original.Source $Original.Source $true)
    Copy-ProjectEntries $Original.Source $folder $files
    $startup = Join-ProjectPath "$copy/Assets/Content" $Original.Settings.startupScene
    [void][IO.Directory]::CreateDirectory((Split-Path $startup))
    [IO.File]::Copy((Join-ProjectPath $Original.Content $Original.Settings.startupScene), $startup)
    [IO.File]::Copy((Resolve-RealPath "$($Original.Root)/CMakeLists.txt"), "$copy/CMakeLists.txt")
    $version = (Get-Content "$legacySdk/Engine/Version.json" -Raw | ConvertFrom-Json).version
    $text = [IO.File]::ReadAllText($Original.Project, $encoding)
    [IO.File]::WriteAllText("$copy/Dungeon.cueproj", ($text -creplace '(?m)^engineVersion=[^\r\n]+', "engineVersion=$version"), $encoding)
    Invoke-DungeonBuild 'ReferenceConfig' (@('-S', $copy, '-B', "$work/ReferenceBuild") + $generator + @(
        '-DCMAKE_CONFIGURATION_TYPES=Debug;Development;Release', '-DCUE_GAME_PLATFORM=Windows',
        '-DCUE_GAME_ARCHITECTURE=x64', "-DCUE_ENGINE_ROOT=$legacySdk"))
    Invoke-DungeonBuild 'ReferenceBuild' @('--build', "$work/ReferenceBuild", '--config', 'Development',
        '--target', 'CueGame_Dungeon', '--parallel', '2')
    return $copy
}

# 接続先の DLL を実際にロードし、Engine で読んだ全 Script の型、項目、順番と保持値を検証する
function Test-DungeonModule($Project, [string]$BuildRoot, [string]$Label, [string]$Sdk) {
    $module = Resolve-RealPath "$BuildRoot/Build/Windows/x64/Development/Runtime/CueGame_Dungeon.dll"
    $documents = @($Project.Documents | ForEach-Object { Join-ProjectPath $Project.Content $_.Path })
    $result = @(& "$probes/DescribeDungeon.exe" $module @documents)
    if ($LASTEXITCODE) {
        throw "Script or scene validation failed: $Label"
    }
    $result | Set-Content -LiteralPath "$work/$Label.tsv" -Encoding utf8NoBOM
    # 先頭の ABI 行だけは各 SDK と照合する。残りの登録情報は順序も含めて完全一致を求める
    $abi = Get-CueSdkScriptAbi $Sdk
    if ($result.Count -lt 2 -or $result[0] -cne "abi`t$abi") {
        throw "Unexpected Script ABI for $Label (expected $abi): $module"
    }
    $types = @($result -clike 'type*' | ForEach-Object { ($_ -split '\t')[1] })
    $instances = @($result -clike 'script*')
    if (($types -join ',') -cne ($Project.Bindings -join ',') -or !$instances.Count) {
        throw "DLL and ScriptSources.cueide disagree: $Label"
    }
    $count = ($instances | ForEach-Object { [int]($_ -split '\t')[-1] } | Measure-Object -Sum).Sum
    Write-Host "$Label - ABI $abi, types $($types.Count), fields $(@($result -clike 'field*').Count), assignments $($instances.Count), saved values $count"
    return $result[1..($result.Count - 1)]
}

# ユーザーの通常セーブと展示用セーブから隔離する。タイムアウト時は自分が作成した子だけを停止する
function Invoke-DungeonProcess([string]$Program, [string[]]$Parameters, [string]$Sandbox, [string]$Name) {
    $quoted = @($Parameters | ForEach-Object { '"' + $_ + '"' })
    $start = @{
        FilePath = $Program; WorkingDirectory = (Split-Path $Program); ArgumentList = $quoted
        Environment = @{ LOCALAPPDATA = $Sandbox; DUNGEON_EXHIBITION = '0' }
        WindowStyle = 'Hidden'; PassThru = $true
        RedirectStandardError = "$work/$Name.stderr"; RedirectStandardOutput = "$work/$Name.stdout"
    }
    $child = Start-Process @start
    try {
        if (!$child.WaitForExit(120000)) {
            $child.Kill()
            $child.WaitForExit()
            throw "Timed out: $Name"
        }
        if ($child.ExitCode) {
            Get-Content -LiteralPath "$work/$Name.stderr" -Tail 12 | Out-Host
            throw "Child failed: $Name ($($child.ExitCode))"
        }
    } finally {
        $child.Dispose()
    }
}

function Test-DungeonSaves([string]$NextId, [bool]$HasNativeMigration) {
    $sandbox = (New-Item -ItemType Directory -Path "$work/Saves").FullName
    [IO.File]::WriteAllText("$sandbox/test-profile", 'isolated')
    $old = "$probes/OriginalStorage.exe"
    $new = if ($HasNativeMigration) { "$probes/MigratedStorage.exe" } else { $old }
    # 旧版で保存した進行・音量を移行版で読み、所持金を更新して旧版に戻して読む
    Invoke-DungeonProcess $old @($sandbox, 'seed', $NextId) $sandbox 'Seed'
    $save = Join-Path $sandbox 'Dungeon/campaign.txt'
    Copy-Item -LiteralPath "$sandbox/Dungeon" -Destination "$work/Seed" -Recurse
    Invoke-DungeonProcess $new @($sandbox, 'update', $NextId) $sandbox 'Update'
    Invoke-DungeonProcess $old @($sandbox, 'verify', $NextId) $sandbox 'Verify'
    foreach ($case in 'legacy', 'invalid') {
        $row = if ($case -eq 'legacy') { '1 2 25 1 1 0' } else { '1 2 25 1 0 1' }
        [IO.File]::WriteAllText($save, $row + [char]10, $encoding)
        Invoke-DungeonProcess $old @($sandbox, $case, $NextId) $sandbox "Original-$case"
        if ($HasNativeMigration) {
            Invoke-DungeonProcess $new @($sandbox, $case, $NextId) $sandbox "Migrated-$case"
        }
    }
    Write-Host "PASS native storage (migration=$HasNativeMigration) - v2, audio settings, legacy and invalid equipment"
}

function Test-DungeonApp($Project, [string]$Label, [switch]$NoSave) {
    # App の保存先と実行フォルダを分離し、起動時のログやキャッシュで既存の配布物を汚さない
    $config = if ($Label -eq 'Original') { 'Release' } else { $AppConfig }
    $origin = Resolve-RealPath "$($Project.Root)/Build/Windows/x64/$config/App"
    $folder = (New-Item -ItemType Directory -Path "$work/$Label-App").FullName
    Copy-ProjectEntries $origin $folder @(Get-ProjectEntries $origin $origin $false)
    $startup = Read-CueSettings "$folder/GameStartup.cueapp"
    if ($startup.projectId -cne $Project.Settings.projectId -or $startup.startupSceneAssetId -cne $Project.StartupId -or
        $startup.configuration -cne $config -or $startup.gameTarget -cne $Project.Settings.gameTarget) {
        throw "Unexpected installed project or startup scene: $Label"
    }
    $sandbox = (New-Item -ItemType Directory -Path "$work/$Label-Profile").FullName
    $progress = "$sandbox/Dungeon/campaign.txt"
    $audio = "$sandbox/Dungeon/audio.txt"
    if ($usesSlots -and $Label -ne 'Original') {
        # --frames は通常の製品 App と同じ保存領域を使う。既知フォルダー内に試験専用 ID を発行する
        $id = [guid]::NewGuid().ToString('D')
        foreach ($name in 'GameStartup.cueapp', 'GamePackage.cuepackage') {
            $metadata = Join-Path $folder $name
            $text = [IO.File]::ReadAllText($metadata, $encoding)
            $original = "projectId=$($startup.projectId)"
            if (!$text.Contains($original)) { throw "Mismatched project ID in $name" }
            [IO.File]::WriteAllText($metadata, $text.Replace($original, "projectId=$id"), $encoding)
        }
        $slots = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) "CueSaves/$id"
        $null = New-Item -ItemType Directory -Path $slots
        $progress = "$slots/0.cuesave"
        $audio = "$slots/1.cuesave"
    } else {
        [void][IO.Directory]::CreateDirectory("$sandbox/Dungeon")
    }
    [IO.File]::Copy("$work/Seed/audio.txt", $audio)
    if (!$NoSave) {
        [IO.File]::Copy("$work/Seed/campaign.txt", $progress)
    }
    $report = Join-Path $work "$Label-App.txt"
    $options = @('--frames', '48', '--validation-report', $report)
    if ($Label -ne 'Original') {
        # 元の配布版は画像取得オプションを持たない
        $options += @('--validation-image', "$work/$Label.ppm")
    }
    Invoke-DungeonProcess "$folder/Dungeon.exe" $options $sandbox "$Label-Launch"
    $metrics = Read-CueSettings $report
    if ($metrics.staticRegistration -cne 'true' -or $metrics.normalShutdown -cne 'true' -or
        $metrics.hasCamera -cne 'true' -or [int]$metrics.completedRenders -lt 48 -or
        [int]$metrics.completedSimulationTicks -lt 1 -or [int]$metrics.meshCount -lt 1) {
        throw "App failed to simulate or draw: $report"
    }
    if (($NoSave -and (Test-Path -LiteralPath $progress)) -or
        (!$NoSave -and (Get-FileHash -LiteralPath "$work/Seed/campaign.txt").Hash -cne
            (Get-FileHash -LiteralPath $progress).Hash)) {
        throw "Startup changed saved progress: $Label"
    }
    if ($usesSlots -and $Label -ne 'Original') {
        if (!$NoSave) { [IO.File]::Move($progress, "$sandbox/0.cuesave") }
        [IO.File]::Move($audio, "$sandbox/1.cuesave")
        [IO.Directory]::Delete($slots, $false)
    }
    Write-Host "$Label - $config $($metrics.completedRenders) renders / $($metrics.completedSimulationTicks) ticks / $($metrics.meshCount) meshes"
    return $metrics
}

# 同じ移行版でセーブの有無だけを変え、タイトルの続行欄と進行状況欄がそれぞれ変化するか確認する
function Test-DungeonTitle {
    $saved = [IO.File]::ReadAllBytes("$work/Migrated.ppm")
    $empty = [IO.File]::ReadAllBytes("$work/NoSave.ppm")
    $header = [Text.Encoding]::ASCII.GetString($saved, 0, 32)
    if ($header -cnotmatch '^P6\n(\d+) (\d+)\n255\n') {
        throw 'Unexpected FinalColor format'
    }
    $offset = $Matches[0].Length
    $width = [int]$Matches[1]
    $height = [int]$Matches[2]
    if ($saved.Length -ne $offset + $width * $height * 3 -or $empty.Length -ne $saved.Length -or
        [Text.Encoding]::ASCII.GetString($empty, 0, $offset) -cne $Matches[0]) {
        throw 'Mismatched FinalColor dimensions'
    }
    # 範囲は DungeonTitle.cs の正規化座標。背景の微小な差を避けるため 16 階調を超える画素を数える
    foreach ($area in @(@('Continue', 0.432, 0.516), @('Progress', 0.64, 0.705))) {
        $changed = 0
        for ($y = [int]($height * $area[1]); $y -lt [int]($height * $area[2]); ++$y) {
            for ($x = [int]($width * 0.28); $x -lt [int]($width * 0.72); ++$x) {
                $pixel = $offset + 3 * ($y * $width + $x)
                for ($c = $pixel; $c -lt $pixel + 3; ++$c) {
                    if ([Math]::Abs([int]$saved[$c] - [int]$empty[$c]) -gt 16) {
                        ++$changed
                        break
                    }
                }
            }
        }
        Write-Host "$($area[0]) - $changed changed pixels"
        if (!$changed) {
            throw "No response to saved progress in $($area[0])"
        }
    }
}

$original = Read-DungeonProject $OriginalProject 'native-cpp' '.cpp'
$probeOptions = @('-S', "$PSScriptRoot/DungeonValidation", '-B', "$work/Probe") + $generator +
    @("-DengineBuild=$hostBuild", "-DhostConfig=$HostConfig", "-DoriginalSource=$($original.Source)")
if ($MigratedProject) {
    $migrated = Read-DungeonProject $MigratedProject 'cue-runtime' '.cs'
    Assert-IndependentPaths $original.Root $migrated.Root
    if ($original.Settings.projectId -cne $migrated.Settings.projectId -or $original.StartupId -cne $migrated.StartupId -or
        ($original.Bindings -join ',') -cne ($migrated.Bindings -join ',') -or
        (Compare-Object $original.Documents $migrated.Documents -Property Path, Hash -CaseSensitive)) {
        throw 'Project identity, registration order or Scene/Prefab bytes changed'
    }
    $usesSlots = !(Test-Path -LiteralPath "$($migrated.Source)/Native/DungeonStorage.cpp")
    if (!$usesSlots) {
        $probeOptions += "-DmigratedSource=$($migrated.Source)/Native"
    } else {
        if (Select-String -Path "$($migrated.Source)/*.cs" -Pattern '\bNative(Base|Call)\b' -Quiet) {
            throw 'A game-specific native binding remains in the migrated project'
        }
        Write-Host 'Run VerifyCampaign.ps1 for slot compatibility and full campaign playback.'
    }
}

[void](New-Item -ItemType Directory -Path $work)
Write-Host "Fixture $work"
Invoke-DungeonBuild 'ProbeConfig' $probeOptions
Invoke-DungeonBuild 'ProbeBuild' @('--build', "$work/Probe", '--config', $probeConfig, '--parallel', '2')
$reference = New-DungeonReference $original
$expected = Test-DungeonModule $original $reference 'Original' $legacySdk
if ($MigratedProject) {
    $actual = Test-DungeonModule $migrated $migrated.Root 'Migrated' $engine
    $differences = Compare-Object $expected $actual -CaseSensitive -SyncWindow 0
    if ($differences) {
        $differences | Select-Object -First 10 | Format-Table | Out-Host
        throw 'DLL registration, property metadata or instance order changed'
    }
}
Test-DungeonSaves $original.NextId ([bool]$MigratedProject -and !$usesSlots)
if (!$SkipApp) {
    $before = Test-DungeonApp $original 'Original'
    if ($MigratedProject) {
        $after = Test-DungeonApp $migrated 'Migrated'
        if ($before.meshCount -cne $after.meshCount) {
            throw 'Title mesh count changed'
        }
        $null = Test-DungeonApp $migrated 'NoSave' -NoSave
        Test-DungeonTitle
    }
}
Write-Output "PASS Dungeon (migration=$([bool]$MigratedProject), app=$(!$SkipApp))"

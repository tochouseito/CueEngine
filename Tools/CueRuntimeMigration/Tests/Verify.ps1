#requires -Version 7.4
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$engine = [IO.Path]::GetFullPath((Join-Path $root '../..'))
$migrate = Join-Path $root 'Migrate.ps1'
$restore = Join-Path $root 'Restore.ps1'
$temp = [IO.Directory]::CreateTempSubdirectory('CueMigrationTest-').FullName

function Assert-MigrationFailure([scriptblock]$Action, [string]$Expected) {
    try {
        $null = & $Action
        throw 'Unexpected success'
    } catch {
        if (!$_.Exception.Message.Contains($Expected)) {
            throw
        }
    }
}

try {
    $sample = Join-Path $PSScriptRoot 'Fixtures/Legacy/Samples/RotateCube'
    $project = Join-Path $sample 'RotateCube.cueproj'
    $before = (Get-FileHash -LiteralPath $project).Hash
    $plan = & $migrate -Project $project -Backup "$temp/Backup" -Destination "$temp/Migrated" | ConvertFrom-Json
    if ($plan.Report.NeedsManualPort -ne 0 -or $plan.Report.Scripts[0].Method -cne 'known-source' -or
        ![IO.File]::Exists("$temp/Migrated/Source/RotateCube.cs") -or
        'scriptMode=cue-runtime' -cnotin [IO.File]::ReadAllLines("$temp/Migrated/RotateCube.cueproj") -or
        'script.sample.RotateCube=RotateCube.cs' -cnotin [IO.File]::ReadAllLines("$temp/Migrated/Source/ScriptSources.cueide")) {
        throw 'Legacy RotateCube was not migrated correctly'
    }
    Assert-MigrationFailure { & $migrate -Project $project -Backup "$temp/Backup" } 'unused directory'
    Assert-MigrationFailure { & $migrate -Project $project -Backup "$temp/Other" -Destination "$temp/Migrated" } 'unused directory'
    Assert-MigrationFailure { & $migrate -Project $project -Backup "$sample/UnexpectedBackup" } 'disjoint'
    $recovered = & $restore -Backup "$temp/Backup" -Destination "$temp/Old"
    if ((Get-FileHash -LiteralPath $recovered).Hash -cne $before -or (Get-FileHash -LiteralPath $project).Hash -cne $before) {
        throw 'Project hash mismatch'
    }
    Assert-MigrationFailure { & $restore -Backup "$temp/Backup" -Destination "$temp/Old" } 'unused directory'

    # 補助ソースを選択した完全移行でも、作業中の元 Source は触らない
    $scripts = Join-Path $temp 'Ports'
    [void][IO.Directory]::CreateDirectory("$scripts/Native")
    [IO.File]::WriteAllText("$scripts/Native/Helper.cpp", '// Native helper')
    $full = & $migrate -Project $project -Backup "$temp/FullBackup" -Destination "$temp/Full" `
        -Scripts $scripts -ReplaceNativeSources | ConvertFrom-Json
    if (!$full.Destination -or [IO.File]::Exists("$temp/Full/Source/RotateCube.cpp") -or
        ![IO.File]::Exists("$temp/FullBackup/Project/Source/RotateCube.cpp") -or
        ![IO.File]::Exists("$temp/Full/Source/Native/Helper.cpp") -or
        ([IO.File]::ReadAllText("$temp/Full/Source/CMakeLists.txt") -notmatch 'RotateCubeGame.Static PRIVATE Native/Helper.cpp')) {
        throw 'Full migration did not isolate the original, C# and native helper sources'
    }

    # 内容が変わった既知の型を自動移行しない。利用者が明示した C# は署名・構文を検査する
    [IO.File]::AppendAllText("$temp/Old/Source/RotateCube.cpp", '// manual changes')
    $analysis = & $migrate -Project $recovered | ConvertFrom-Json
    if ($analysis.NeedsManualPort -ne 1 -or $analysis.Scripts[0].Method -cne 'manual-required') {
        throw 'Unrecognized C++ was silently replaced'
    }
    Assert-MigrationFailure {
        & $migrate -Project $recovered -Backup "$temp/ManualBackup" -Destination "$temp/Manual"
    } 'Supply all remaining'
    $manual = & $migrate -Project $recovered -Backup "$temp/ManualBackup" -Destination "$temp/Manual" -Scripts "$temp/Migrated/Source" | ConvertFrom-Json
    if ($manual.Report.Scripts[0].Method -cne 'supplied') {
        throw 'Expected explicit manual script'
    }
    [IO.File]::AppendAllText("$temp/Backup/Project/Source/RotateCube.cpp", '// corrupt')
    Assert-MigrationFailure { & $restore -Backup "$temp/Backup" -Destination "$temp/Corrupt" } 'content mismatch'
    if ([IO.Directory]::Exists("$temp/Corrupt")) {
        throw 'Corrupt backup was published'
    }

    foreach ($template in 'Empty3D', 'RotateCube') {
        $legacy = Join-Path $temp $template
        [void][IO.Directory]::CreateDirectory("$legacy/Assets/Source")
        [void][IO.Directory]::CreateDirectory("$legacy/Assets/Content")
        $original = Join-Path $PSScriptRoot "Fixtures/Legacy/Templates/$template/Source"
        $class = if ($template -eq 'RotateCube') { 'RotateCube' } else { 'EmptyBehaviour' }
        foreach ($file in "$class.cpp", 'ScriptSources.cueide') {
            [IO.File]::Copy("$original/$file", "$legacy/Assets/Source/$file")
        }
        $text = [IO.File]::ReadAllText($project).Replace('sourceRoot=Source','sourceRoot=Assets/Source').Replace('contentRoot=Content','contentRoot=Assets/Content')
        [IO.File]::WriteAllText("$legacy/Legacy.cueproj", ($text.TrimEnd() + [Environment]::NewLine + 'scriptMode=native-cpp'))
        $converted = & $migrate -Project "$legacy/Legacy.cueproj" -Backup "$legacy-backup" -Destination "$legacy-new" | ConvertFrom-Json
        if ($converted.Report.Scripts[0].Method -cne 'known-source' -or
            (Get-FileHash -LiteralPath "$legacy-new/Assets/Source/$class.cs").Hash -cne (Get-FileHash -LiteralPath "$engine/Templates/$template/Source/$class.cs").Hash) {
            throw "Template conversion failed: $template"
        }
    }
    Write-Output 'PASS CueRuntime.Migration (legacy, templates, manual, overlap refusal, recovery and tamper detection)'
} finally {
    $confirmed = (Resolve-Path -LiteralPath $temp).ProviderPath
    if ($confirmed -ceq $temp -and [IO.Path]::GetFileName($confirmed).StartsWith('CueMigrationTest-') -and
        [IO.Path]::GetDirectoryName($confirmed) -eq [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath())) {
        Remove-Item -LiteralPath $confirmed -Recurse -Force
    }
}

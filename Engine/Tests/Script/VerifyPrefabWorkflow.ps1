param(
    [Parameter(Mandatory)][string]$OutputDirectory,
    [string]$BuildTree = 'out/build/windows-vs2026',
    [ValidateSet('Debug','Development','Release')][string]$Configuration = 'Debug'
)

# 配布される Project にテスト用処理を入れず、新しい作業ディレクトリでだけ原本を編集する
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot/../../..").Path
$build = (Resolve-Path -LiteralPath $BuildTree).Path
$cache = Get-Content -LiteralPath "$build/CMakeCache.txt" -Raw
$original = [regex]::Match($cache, '(?m)^CUE_GAME_PROJECT:FILEPATH=(.*)$')
if (!$original.Success -or !$cache.Contains("CMAKE_HOME_DIRECTORY:INTERNAL=$($repo.Replace('\','/'))")) {
    throw 'Specify a configured CueEngine build directory.'
}
$previous = $original.Groups[1].Value.Trim()
$root = (New-Item -ItemType Directory -Path $OutputDirectory).FullName
Copy-Item -Path "$PSScriptRoot/PrefabWorkflow/*" -Destination $root -Recurse
$content = (New-Item -ItemType Directory -Path "$root/Content/Scenes" -Force).Parent.FullName
$test = "$build/Engine/Tests/$Configuration/CuePrefabWorkflowTests.exe"
$playHost = "$build/bin/$Configuration/CuePlayHost.exe"
$runtime = "$root/Build/Windows/x64/$Configuration"
$app = "$runtime/App"

function Invoke-WorkflowBuild([string]$Name, [string[]]$Targets) {
    & cmake --build $build --config $Configuration --parallel 4 --target @Targets *> "$root/$Name.log"
    if ($LASTEXITCODE) { throw "Build failed. See $root/$Name.log" }
}

function Test-Workflow([int]$Height) {
    & $test --play "$content/Scenes/Main.cuescene" $playHost "$runtime/Runtime/PrefabWorkflowGame.dll" "Workflow|reused|$Height" *> "$root/play$Height.log"
    if ($LASTEXITCODE) { throw "Play failed. See $root/play$Height.log" }

    # ログ出力を無効にした製品 App でも、全経路を通ったことを最終描画行列から判定する
    $report = "$root/app$Height.txt"
    $process = Start-Process -FilePath "$app/PrefabWorkflow.exe" -WorkingDirectory $app -PassThru -WindowStyle Hidden `
        -ArgumentList "--frames 120 --validation-report `"$report`"" -RedirectStandardError "$root/app$Height.err"
    if (!$process.WaitForExit(120000)) {
        $process.Kill()
        throw "App timeout ($Height)"
    }
    if ($process.ExitCode -ne 0) { throw "App failed. See $root/app$Height.err" }
    $data = ConvertFrom-StringData (Get-Content -LiteralPath $report -Raw)
    $world = $data.finalWorld.Split(',')
    if ($data.normalShutdown -ne 'true' -or $data.hasCamera -ne 'true' -or $data.staticRegistration -ne 'true' -or
        [int]$data.completedRenders -ne 120 -or [int]$data.meshCount -ne 28 -or $world.Length -ne 16 -or
        [double]$world[12] -ne -4 -or [double]$world[13] -ne $Height) {
        throw "Scene/Spawn/Pool mismatch. See $report"
    }
    Write-Output "Play + App: height=$Height meshes=$($data.meshCount) frames=$($data.completedRenders)"
}

function Get-WorkflowHashes {
    Get-ChildItem -LiteralPath $content -Recurse -File | Sort-Object FullName |
        ForEach-Object { "$($_.FullName) $((Get-FileHash -LiteralPath $_.FullName).Hash)" }
}

Invoke-WorkflowBuild 'author' @('CuePrefabWorkflowTests')
& $test --author $content
if ($LASTEXITCODE) { throw 'Editor authoring failed.' }
$before = Get-WorkflowHashes
try {
    & cmake -S $repo -B $build "-DCUE_GAME_PROJECT:FILEPATH=$root/PrefabWorkflow.cueproj" *> "$root/configure.log"
    if ($LASTEXITCODE) { throw "Configure failed. See $root/configure.log" }
    Invoke-WorkflowBuild 'first' @('PrefabWorkflowGame','Cue.GameAppPackage')
    Test-Workflow 1
    & $test --change $content
    if ($LASTEXITCODE) { throw 'Weapon edit failed.' }
    Invoke-WorkflowBuild 'recook' @('Cue.GameAppPackage')
    Test-Workflow 2
    $diff = @(Compare-Object $before (Get-WorkflowHashes))
    if ($diff.Count -ne 2 -or ($diff | Where-Object { !$_.InputObject.StartsWith("$content\Weapon.cueprefab ") })) {
        throw 'Unexpected source modification.'
    }
} finally {
    & cmake -S $repo -B $build "-DCUE_GAME_PROJECT:FILEPATH=$previous" *> "$root/restore.log"
    if ($LASTEXITCODE) { throw "Restore failed. See $root/restore.log" }
}

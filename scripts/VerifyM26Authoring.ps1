param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [ValidateSet('AnimationController', 'NavigationLinks', 'GameUI', 'All')][string]$Sample = 'All',
    [ValidateSet('Development', 'Release', 'Debug')][string]$Configuration = 'Development'
)

# 指定済みの検証専用ツリーだけを再構成する。通常開発用のプリセットとサンプル本体は変更しない
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot/..").Path
$build = (Resolve-Path -LiteralPath $BuildDirectory).Path
$cache = Get-Content -LiteralPath "$build/CMakeCache.txt" -Raw
$source = [regex]::Match($cache, '(?m)^CMAKE_HOME_DIRECTORY:INTERNAL=(.+)$').Groups[1].Value.Trim()
if (!$source -or (Resolve-Path -LiteralPath $source).Path -ne $repo -or $build -eq "$repo\out\build\windows-vs2026") {
    throw 'Specify a separate CueEngine test build tree.'
}
$destination = (New-Item -ItemType Directory -Path $OutputDirectory).FullName
$tests = "$build/Engine/Tests/$Configuration"
$play = "$build/bin/$Configuration/CuePlayHost.exe"

function Invoke-SampleBuild([string]$Name, [string[]]$Targets) {
    & cmake --build $build --config $Configuration --parallel 4 --target @Targets *> "$destination/$Name.log"
    if ($LASTEXITCODE) { throw "Build failed. See $destination/$Name.log" }
}

function Test-AppFrame([string]$Name, [string]$App, [int]$Frame, [string]$Label) {
    $stem = "$destination/$Name-$Label"
    $arguments = "--frames $Frame --validation-report ""$stem.txt"" --validation-image ""$stem.ppm"""
    $process = Start-Process -FilePath "$App/$Name.exe" -WorkingDirectory $App -ArgumentList $arguments -WindowStyle Hidden -PassThru
    if (!$process.WaitForExit(120000)) {
        $process.Kill()
        throw "Timed out at $Name $Label"
    }
    if ($process.ExitCode) { throw "App failed at $Name $Label ($($process.ExitCode))" }
    $data = ConvertFrom-StringData (Get-Content -LiteralPath "$stem.txt" -Raw)
    if ($data.normalShutdown -ne 'true' -or $data.hasCamera -ne 'true' -or
        $data.staticRegistration -ne 'true' -or [int]$data.completedRenders -ne $Frame -or !(Test-Path -LiteralPath "$stem.ppm")) {
        throw "Invalid report $stem.txt"
    }
    Write-Output "$Name $Label  renders=$Frame meshes=$($data.meshCount) ticks=$($data.completedSimulationTicks)"
    if ($Name -eq 'NavigationLinks') {
        # サンプルの先頭メッシュは Walker の子。開始位置と開扉後の目的地を実際の描画行列で比較する
        $initial = $data.initialWorld.Split(',')
        $final = $data.finalWorld.Split(',')
        $expected = if ($Label -eq 'blocked') { -9 } else { 9 }
        if ([math]::Abs([double]$initial[12]+9) -gt 0.1 -or [math]::Abs([double]$final[12]-$expected) -gt 0.2 -or
            ($Label -eq 'arrived' -and [math]::Abs([double]$final[13]-2.4) -gt 0.2)) {
            throw "Unexpected Walker transform in $stem.txt ($($data.finalWorld))"
        }
    }
}

foreach ($name in 'AnimationController', 'NavigationLinks', 'GameUI') {
    if ($Sample -ne 'All' -and $Sample -ne $name) { continue }
    $project = (New-Item -ItemType Directory -Path "$destination/$name").FullName
    foreach ($item in 'Content', 'Source', "$name.cueproj") {
        Copy-Item -LiteralPath "$repo/Samples/$name/$item" -Destination $project -Recurse
    }
    $animation = $name -eq 'AnimationController'
    $ui = $name -eq 'GameUI'
    $scene = if ($animation) { 'Controller' } elseif ($ui) { 'Hud' } else { 'Bridge' }
    $mode = if ($animation) { '--animation-controller' } elseif ($ui) { '--game-ui' } else { '--navigation-links' }
    $module = if ($ui) { 'GameUiGame.dll' } else { $name + 'Game.dll' }
    $file = "$project/Content/Scenes/$scene.cuescene"
    $result = "$project/Build/Windows/x64/$Configuration"

    & cmake -S $repo -B $build "-DCUE_GAME_PROJECT=$project/$name.cueproj" *> "$destination/$name-configure.log"
    if ($LASTEXITCODE) { throw "Configure failed for $name" }
    Invoke-SampleBuild "$name-tools" @('CueEditorApplicationTests','CueEditorSceneTests','CueScriptPlayTests','CuePlayHost')
    # GameUI は旧形式のまま読み込めることも検査するので、再保存しない
    if (!$ui) {
        & "$tests/CueEditorApplicationTests.exe" --prepare-sample $file
        if ($LASTEXITCODE) { throw "Editor round trip failed for $name" }
    }
    Invoke-SampleBuild "$name-app" @('Cue.GameAppPackage')
    & "$tests/CueScriptPlayTests.exe" $mode $play "$result/Runtime/$module" $file
    if ($LASTEXITCODE) { throw "Play or Debug Play failed for $name" }
    if ($ui) {
        Write-Output 'GameUI legacy scene verified in Play + Debug Play'
        Test-AppFrame $name "$result/App" 60 hud
        & python "$PSScriptRoot/CheckControllerFrames.py" $destination --hud
        if ($LASTEXITCODE) { throw 'No HUD at the expected panel location' }
        continue
    }
    Write-Output "$name saved, reloaded and verified in Play + Debug Play"

    if ($animation) {
        Test-AppFrame $name "$result/App" 14 idle
        Test-AppFrame $name "$result/App" 61 walk
        Test-AppFrame $name "$result/App" 105 run
        # 材質のパラメーターだけを変えた場合も、差分 Cook が配布用パックへ反映することを検査する
        $material = "$project/Content/Materials/Marker.cuemat"
        $text = [IO.File]::ReadAllText($material)
        $edited = $text.Replace('Tint,0.93,0.125,0.016,1','Tint,0.016,0.93,0.125,1')
        if ($text -eq $edited) { throw 'The sample no longer contains Tint' }
        [IO.File]::WriteAllText($material, $edited)
        Invoke-SampleBuild "$name-tint" @('Cue.GameAppPackage')
        Test-AppFrame $name "$result/App" 14 tint
        & python "$PSScriptRoot/CheckControllerFrames.py" $destination
        if ($LASTEXITCODE) { throw 'Animation, instance state or material pixels differ' }
    }
    else {
        Test-AppFrame $name "$result/App" 20 blocked
        Test-AppFrame $name "$result/App" 320 arrived
    }
}

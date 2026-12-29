param(
    [Parameter(Mandatory)][ValidateSet('Sample', 'CueRuntime', 'CueRuntimeTables', 'CueRuntimeAuthoring')][string]$Mode,
    [Parameter(Mandatory)][string]$EngineRoot,
    [Parameter(Mandatory)][string]$CMake,
    [Parameter(Mandatory)][string]$Toolchain,
    [Parameter(Mandatory)][string]$VcpkgRoot,
    [Parameter(Mandatory)][string]$EngineVersion,
    [Parameter(Mandatory)][string]$EditorTest,
    [Parameter(Mandatory)][string]$ProjectTool,
    [Parameter(Mandatory)][string]$AppTest,
    [string]$FixtureParent = $env:CUE_TEST_FIXTURE_PARENT
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false

# MSBuild が深い Fixture Path で失敗しないよう、短い専用 Root を作る
if (!$FixtureParent) { $FixtureParent = Join-Path $EngineRoot 'out' }
# 配布試験は今回の SDK のサンプルと製品ライブラリを使う。通常の開発時は従来のソース構成も検証する
if ($env:CUE_TEST_APP_SDK)
{
    $EngineRoot = (Resolve-Path -LiteralPath $env:CUE_TEST_APP_SDK).Path
    $ProjectTool = Join-Path $EngineRoot 'Bin/Tools/CueProjectTool.exe'
}
$taskParent = [IO.Directory]::CreateDirectory($FixtureParent).FullName
$taskRoot = Join-Path $taskParent ('r' + [Guid]::NewGuid().ToString('N').Substring(0, 7))
New-Item -ItemType Directory -Path $taskRoot -ErrorAction Stop | Out-Null
$taskProject = Join-Path $taskRoot 'Game'
$taskTestTables = $Mode -eq 'CueRuntimeTables'
$taskAuthoring = $Mode -eq 'CueRuntimeAuthoring'

try
{
    if ($Mode -eq 'Sample')
    {
        # Source と Content だけを複写し、Sample 本体と既存の成果物を変更しない
        $taskSample = Join-Path $EngineRoot 'Samples/RotateCube'
        New-Item -ItemType Directory -Path $taskProject | Out-Null
        foreach ($taskName in 'RotateCube.cueproj', 'Source', 'Content')
        {
            Copy-Item -LiteralPath (Join-Path $taskSample $taskName) -Destination $taskProject -Recurse
        }
        $taskProjectFile = Join-Path $taskProject 'RotateCube.cueproj'
    }
    else
    {
        $taskOutput = & $ProjectTool create --directory $taskProject --name 'Rotate Cube Runtime' `
            --application-name RotateRuntime --template RotateCube --engine-version $EngineVersion
        if ($LASTEXITCODE -ne 0) { throw "ProjectTool create failed: $taskOutput" }
        $taskCreated = $taskOutput | ConvertFrom-Json
        if (!$taskCreated.success) { throw "ProjectTool create failed: $($taskCreated.message)" }
        $taskProjectFile = Join-Path $taskProject 'RotateRuntime.cueproj'
    }

    if ($taskAuthoring)
    {
        # 自動採番した隔離 Project にだけ検証 Script と 1×1 の PNG を置く
        $layout = ConvertFrom-StringData ([IO.File]::ReadAllText($taskProjectFile))
        $content = Join-Path $taskProject $layout.contentRoot
        $source = Join-Path $taskProject $layout.sourceRoot
        $pixel = [Convert]::FromBase64String('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=')
        [IO.File]::WriteAllBytes((Join-Path $content 'Color.png'), $pixel)

        # 本文サイズ以内で旧 Cook 上限を超える。最終 Object は Script から名前で検索する
        $scene = Join-Path $content $layout.startupScene
        $objects = [Text.StringBuilder]::new()
        $count = ([regex]::Matches([IO.File]::ReadAllText($scene), '(?m)^\[object ')).Count
        for ($number = $count + 1; $number -le 4097; ++$number)
        {
            [void]$objects.AppendLine("`n[object $([guid]::NewGuid())]")
            [void]$objects.AppendLine("name=Boundary$number`nactive=true")
            [void]$objects.AppendLine("transform.position=0,0,0`ntransform.rotation=0,0,0,1`ntransform.scale=1,1,1")
        }
        [IO.File]::AppendAllText($scene, $objects.ToString())
    }

    if ($taskTestTables)
    {
        $taskLayout = ConvertFrom-StringData ([IO.File]::ReadAllText($taskProjectFile))
        $taskContent = Join-Path $taskProject $taskLayout.contentRoot
        $source = Join-Path $taskProject $taskLayout.sourceRoot

        # 実際の CSV を Editor と製品の両方で使い、Script の型付き参照と日英の保持を検証する
        $taskData = [IO.Directory]::CreateDirectory((Join-Path $taskContent 'Data')).FullName
        [IO.File]::WriteAllText((Join-Path $taskData 'Items.csv'),
            "id,name_key,attack,price`niron_sword,item.iron_sword.name,12,300`n")
        [IO.File]::WriteAllText((Join-Path $taskData 'ItemNames.csv'),
            "key,ja,en`nitem.iron_sword.name,鉄の剣,Iron Sword`nenemy.slime.name,スライム,Slime`n")
        [IO.File]::WriteAllText((Join-Path $taskData 'Enemies.csv'),
            "id,name_key,hp,attack,attack_interval_ms`nslime,enemy.slime.name,32,3,750`n")
    }

    if ($taskAuthoring -or $taskTestTables)
    {
        # C# の型登録・プロパティ・更新を残し、テスト専用の検査だけを NativeBase に委譲する
        $case = if ($taskAuthoring) { 'Authoring' } else { 'Tables' }
        $fixture = Join-Path $PSScriptRoot "Fixtures/$case"
        $native = [IO.Directory]::CreateDirectory((Join-Path $source 'Native')).FullName
        Copy-Item -LiteralPath "$fixture/Check$case.h" -Destination $native
        Copy-Item -LiteralPath "$fixture/RotateCube.cs" -Destination $source -Force
    }

    $taskDescriptor = [IO.File]::ReadAllText($taskProjectFile)
    if (($Mode -eq 'Sample' -and $taskDescriptor -cnotmatch '(?m)^formatVersion=1\r?$') -or
        $taskDescriptor -cnotmatch '(?m)^scriptMode=cue-runtime\r?$')
    {
        throw "Unexpected script mode in $taskProjectFile"
    }
    $taskHash = (Get-FileHash -LiteralPath $taskProjectFile).Hash

    $taskEditorArguments = @($taskProjectFile, $EngineRoot, $CMake, $Toolchain, $VcpkgRoot)
    if ($Mode -eq 'CueRuntime') { $taskEditorArguments += '--package' }
    if ($taskAuthoring) { $taskEditorArguments += '--authoring' }
    if ($taskTestTables) { $taskEditorArguments += '--tables' }
    & $EditorTest @taskEditorArguments
    if ($LASTEXITCODE -ne 0) { throw "Editor integration failed: $LASTEXITCODE" }
    if ($env:CUE_TEST_APP_SDK)
    {
        $link = @(Get-ChildItem -LiteralPath "$taskProject/Intermediate/EditorBuild" -Recurse -Filter CueAppLink.txt)
        if ($link.Count -ne 1 -or [IO.File]::ReadAllText($link[0].FullName).Trim() -cne 'prebuilt')
        {
            throw 'Release integration did not use the candidate SDK libraries'
        }
        # リンク先が正しくても、別構成の ProjectReference でソースを再コンパイルしていないか確認する
        $engineTree = Join-Path $link[0].DirectoryName 'EngineSdk'
        $compiled = Get-ChildItem -LiteralPath $engineTree -Recurse -File -Filter '*.obj' | Select-Object -First 1
        if ($compiled) { throw "Unexpected Engine compilation during App build: $($compiled.FullName)" }
    }

    # 成果物を別 CWD から実行し、製品での姿勢と CSV 再取り込み後の攻撃力を確認する
    $taskExpectedX = if ($taskTestTables) { '0.17' } else { '0.25' }
    $appDirectory = Join-Path $taskProject 'Build/Windows/x64/Release/App'
    if ($taskAuthoring)
    {
        & $AppTest $appDirectory --check-authoring
        if ($LASTEXITCODE -ne 0) { throw "Release App save restore failed: $LASTEXITCODE" }
        Write-Output 'Authoring App passed: binary save, restart, camera and object 4097'
    }
    else
    {
        & $AppTest $appDirectory --check-cooked $taskExpectedX
        if ($LASTEXITCODE -ne 0) { throw "Release App rotation or Cook validation failed: $LASTEXITCODE" }
    }
    if ((Get-FileHash -LiteralPath $taskProjectFile).Hash -ne $taskHash)
    {
        throw 'The existing project descriptor was rewritten'
    }
    Write-Output "$Mode Release App rendered and rotated the edited Cube"
    if ($taskTestTables) { Write-Output 'Release App tables passed: item attack 17, enemy HP 37, Japanese and English names, language switch and missing-key fallback' }
}
catch
{
    Write-Output "RotateCube fixture retained for diagnosis: $taskRoot"
    throw
}

# この呼び出しで新規作成した Root だけを削除する
$taskResolved = (Resolve-Path -LiteralPath $taskRoot).Path
if ((Split-Path -Parent $taskResolved) -ne $taskParent -or $taskResolved -ne $taskRoot)
{
    throw "Unexpected test cleanup path: $taskResolved"
}
Remove-Item -LiteralPath $taskResolved -Recurse -Force

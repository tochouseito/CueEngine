param(
    [Parameter(Mandatory)][ValidateSet('Legacy', 'NativeCpp')][string]$Mode,
    [Parameter(Mandatory)][string]$EngineRoot,
    [Parameter(Mandatory)][string]$CMake,
    [Parameter(Mandatory)][string]$Toolchain,
    [Parameter(Mandatory)][string]$VcpkgRoot,
    [Parameter(Mandatory)][string]$EngineVersion,
    [Parameter(Mandatory)][string]$EditorTest,
    [Parameter(Mandatory)][string]$ProjectTool,
    [Parameter(Mandatory)][string]$AppTest
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false

# MSBuild が深い Fixture Path で失敗しないよう、短い専用 Root を作る
$taskParent = [IO.Directory]::CreateDirectory((Join-Path $EngineRoot 'out')).FullName
$taskRoot = Join-Path $taskParent ('r' + [Guid]::NewGuid().ToString('N').Substring(0, 7))
New-Item -ItemType Directory -Path $taskRoot | Out-Null
$taskProject = Join-Path $taskRoot 'Game'

try
{
    if ($Mode -eq 'Legacy')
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
        $taskOutput = & $ProjectTool create --directory $taskProject --name 'Rotate Cube Native' `
            --application-name RotateNative --template RotateCube --engine-version $EngineVersion --script-mode native-cpp
        if ($LASTEXITCODE -ne 0) { throw "ProjectTool create failed: $taskOutput" }
        $taskCreated = $taskOutput | ConvertFrom-Json
        if (!$taskCreated.success) { throw "ProjectTool create failed: $($taskCreated.message)" }
        $taskProjectFile = Join-Path $taskProject 'RotateNative.cueproj'
    }

    $taskDescriptor = [IO.File]::ReadAllText($taskProjectFile)
    if (($Mode -eq 'Legacy' -and ($taskDescriptor -cnotmatch '(?m)^formatVersion=1\r?$' -or
                                  $taskDescriptor -cmatch '(?m)^scriptMode=')) -or
        ($Mode -eq 'NativeCpp' -and $taskDescriptor -cnotmatch '(?m)^scriptMode=native-cpp\r?$'))
    {
        throw "Unexpected script mode in $taskProjectFile"
    }
    $taskHash = (Get-FileHash -LiteralPath $taskProjectFile).Hash

    & $EditorTest $taskProjectFile $EngineRoot $CMake $Toolchain $VcpkgRoot
    if ($LASTEXITCODE -ne 0) { throw "Editor integration failed: $LASTEXITCODE" }

    # 成果物を別 CWD から実行し、Editor の編集値と回転が製品にも届くことを確認する
    & $AppTest (Join-Path $taskProject 'Build/Windows/x64/Release/App') --rotation-only 0.25
    if ($LASTEXITCODE -ne 0) { throw "Release App rotation failed: $LASTEXITCODE" }
    if ((Get-FileHash -LiteralPath $taskProjectFile).Hash -ne $taskHash)
    {
        throw 'The existing project descriptor was rewritten'
    }
    Write-Output "$Mode Release App rendered and rotated the edited Cube"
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

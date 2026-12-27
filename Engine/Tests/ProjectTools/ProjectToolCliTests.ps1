param(
    [Parameter(Mandatory)][string]$Tool,
    [Parameter(Mandatory)][string]$TestRoot,
    [Parameter(Mandatory)][string]$EngineVersion
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
# CTest から起動した PowerShell でも ProjectTool の UTF-8 JSON に含まれる日本語パスを復元する
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)

# 呼出しごとに所有 Root を分け、既存の Project や他 Test の成果物を変更しない
$taskRoot = Join-Path ([IO.Path]::GetFullPath($TestRoot)) ([Guid]::NewGuid().ToString('N'))
[IO.Directory]::CreateDirectory($taskRoot) | Out-Null
# 現行 SDK の新規作成は指定がなければ C#。既存の方式未指定の読み込み規則とは分離する
$taskDefault = Join-Path $taskRoot '既定'
$taskOutput = & $Tool create --directory $taskDefault --name Game --application-name DefaultGame `
    --template Empty3D --engine-version $EngineVersion
if ($LASTEXITCODE -ne 0 -or
    'scriptMode=cue-runtime' -cnotin [IO.File]::ReadAllLines((Join-Path $taskDefault 'DefaultGame.cueproj')) -or
    !(Test-Path -LiteralPath (Join-Path $taskDefault 'Assets/Source/EmptyBehaviour.cs') -PathType Leaf)) {
    throw "New project did not default to CueRuntime: $taskOutput"
}
# 明示した旧方式は開発版でもディレクトリを作る前に拒否する
$native = Join-Path $taskRoot 'Native'
$rejected = & $Tool create --directory $native --name Game --application-name OldGame --template Empty3D --engine-version $EngineVersion --script-mode native-cpp
if ($LASTEXITCODE -eq 0 -or ($rejected | ConvertFrom-Json).message -ne 'ProjectTool.cue_runtime_required' -or
    (Test-Path -LiteralPath $native)) {
    throw "Native project creation was not rejected before writing: $rejected"
}
$taskProject = Join-Path $taskRoot '日本語 Project'
$taskOutput = & $Tool create --directory $taskProject --name '回転 Game' --application-name TestGame `
    --template RotateCube --engine-version $EngineVersion --script-mode cue-runtime
if ($LASTEXITCODE -ne 0) { throw "Project creation failed: $taskOutput" }
$taskCreated = $taskOutput | ConvertFrom-Json
if ($taskCreated.schemaVersion -ne 1 -or !$taskCreated.success -or $taskCreated.engineVersion -ne $EngineVersion) {
    throw 'Creation response did not match the JSON contract'
}
if (!(Test-Path -LiteralPath $taskCreated.projectFile -PathType Leaf)) { throw 'Created Project is missing' }
if ($taskCreated.projectId -cnotmatch '^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$' -or
    $taskCreated.projectId -eq '00000000-0000-0000-0000-000000000000') {
    throw 'Generated Project UUID does not match the saved ID format'
}
$taskBaseline = [IO.File]::ReadAllBytes($taskCreated.projectFile)
$taskText = [IO.File]::ReadAllText($taskCreated.projectFile)
if ([Regex]::Matches($taskText, '(?m)^scriptMode=cue-runtime\r?$').Count -ne 1) {
    throw 'Creation did not save the selected script mode'
}

$taskOutput = & $Tool validate --project $taskCreated.projectFile
if ($LASTEXITCODE -ne 0) { throw "Project validation failed: $taskOutput" }
$taskValidated = $taskOutput | ConvertFrom-Json
if (!$taskValidated.success -or $taskValidated.projectId -ne $taskCreated.projectId) {
    throw 'Validation changed the Project identity'
}

# 方式の記載がない既存の v2 Project は登録用の検証だけを許し、正本を書き換えない
$taskLegacyProject = Join-Path $taskProject 'Legacy.cueproj'
$taskLegacyText = $taskText -creplace '(?m)^scriptMode=cue-runtime\r?\n', ''
[IO.File]::WriteAllText($taskLegacyProject, $taskLegacyText, [Text.UTF8Encoding]::new($false))
$taskOutput = & $Tool validate --project $taskLegacyProject
if ($LASTEXITCODE -ne 0 -or ($taskOutput | ConvertFrom-Json).projectId -ne $taskCreated.projectId -or
    [IO.File]::ReadAllText($taskLegacyProject) -cne $taskLegacyText) {
    throw 'Legacy Project validation failed or changed the descriptor'
}

# 一覧登録の Metadata 読取りは別 Engine の指定も返す。作成した正本は変更しない
$taskOtherEngineProject = Join-Path $taskProject 'OtherEngine.cueproj'
$taskOtherEngineText = [IO.File]::ReadAllText($taskCreated.projectFile).Replace("engineVersion=$EngineVersion", 'engineVersion=9.9.9')
[IO.File]::WriteAllText($taskOtherEngineProject, $taskOtherEngineText, [Text.UTF8Encoding]::new($false))
$taskOutput = & $Tool validate --project $taskOtherEngineProject
if ($LASTEXITCODE -ne 0) { throw "Other Engine Project metadata validation failed: $taskOutput" }
$taskOtherEngineValidated = $taskOutput | ConvertFrom-Json
if (!$taskOtherEngineValidated.success -or $taskOtherEngineValidated.engineVersion -ne '9.9.9') {
    throw 'Validation did not return the requested other Engine version'
}

$taskOutput = & $Tool create --directory $taskProject --name Game --application-name TestGame `
    --template RotateCube --engine-version $EngineVersion
if ($LASTEXITCODE -eq 0 -or ($taskOutput | ConvertFrom-Json).success) { throw 'Existing Project was overwritten' }
if ([Convert]::ToBase64String([IO.File]::ReadAllBytes($taskCreated.projectFile)) -ne [Convert]::ToBase64String($taskBaseline)) {
    throw 'Existing Project contents changed'
}

$taskOutput = & $Tool validate --project $taskCreated.projectFile --unknown Value
if ($LASTEXITCODE -eq 0 -or ($taskOutput | ConvertFrom-Json).success) { throw 'Unknown arguments were accepted' }

$taskOutput = & $Tool create --directory (Join-Path $taskRoot Invalid) --name Game --application-name Invalid `
    --template RotateCube --engine-version '../bad'
if ($LASTEXITCODE -eq 0 -or ($taskOutput | ConvertFrom-Json).success) { throw 'Invalid Engine version was accepted' }
$taskUnsupported = Join-Path $taskRoot Unsupported
$taskOutput = & $Tool create --directory $taskUnsupported --name Game --application-name Unsupported `
    --template RotateCube --engine-version $EngineVersion --script-mode unsupported
if ($LASTEXITCODE -eq 0 -or ($taskOutput | ConvertFrom-Json).message -cne 'ProjectTool.script_mode' -or
    (Test-Path -LiteralPath $taskUnsupported)) { throw 'Unsupported script mode created files' }
Write-Output 'Project CLI JSON / Unicode / identity / script mode / overwrite / argument checks passed'

param([Parameter(Mandatory)][string]$TestRoot)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'PackageCommon.ps1')
. (Join-Path $PSScriptRoot '../Engine/EnginePackageParts.ps1')
$root = Join-Path (Assert-CuePlainPath $TestRoot) ([Guid]::NewGuid().ToString('N'))
$build = Join-Path $root 'build'
$parts = Join-Path $root 'parts'
$meta = Join-Path $build 'GameLibraries'
$release = Join-Path $parts 'Release/payload'
$development = Join-Path $parts 'Development'
$contract = Join-Path $development 'GameLibraries.json'
foreach ($directory in $meta, $development, (Join-Path $build 'Release'))
{
    [void][IO.Directory]::CreateDirectory($directory)
}

# CMake が生成するリストを模す。Target 名と実際のファイル名が異なるライブラリも含める
$identity = "format=1`nversion=1.0.0`nbuildId=abc`nsdkAbi=1`nscriptAbi=32`nconfiguration=Release`nplatform=Windows`narchitecture=x64`ncompiler=MSVC`n"
$targets = @('Cue.GameHost.Windows', 'Cue.Script', 'Cue.Memory', 'ozz_base')
$record = $identity
$list = foreach ($target in $targets)
{
    $path = Join-Path $build "Release/${target}_r.lib"
    [IO.File]::WriteAllText($path, $target)
    $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    $record += "$target=$hash`n"
    "$target=$path"
}
[IO.File]::WriteAllLines((Join-Path $meta 'Release.txt'), [string[]]$list)
[IO.File]::WriteAllText((Join-Path $meta 'Identity.txt'), $identity)
[IO.File]::WriteAllText((Join-Path $meta 'BuiltRelease.txt'), $record)
$plan = Read-CueGameLibraryPlan $build '' '1.0.0' 'abc' 1
Copy-CueGameLibraries $plan $release
Write-CueJson $contract @{ identity = $plan.Identity; targets = @($plan.Sources.Keys) }

function Join-CueTestParts
{
    # 結合先には元のビルドツリーがなくてもよい
    $destination = Join-Path $root ([Guid]::NewGuid().ToString('N'))
    $merged = Read-CueGameLibraryPlan '' $parts '1.0.0' 'abc' 1
    Copy-CueGameLibraries $merged $destination
    return [IO.File]::ReadAllText((Join-Path $destination 'Lib/Windows/x64/Release/Libraries.txt'))
}
function Assert-CuePartsRejected([string]$Reason)
{
    try { $null = Join-CueTestParts }
    catch
    {
        if ($_.Exception.Message -notlike "*$Reason*") { throw }
        return
    }
    throw "Expected SDK rejection: $Reason"
}
if ((Join-CueTestParts) -cne $record) { throw 'Release library metadata changed in transit' }
foreach ($field in 'version', 'buildId', 'sdkAbi', 'configuration')
{
    Write-CueJson $contract @{ identity = $identity.Replace("$field=", "$field=other"); targets = $targets }
    Assert-CuePartsRejected 'identity does not match'
}
foreach ($field in 'compiler', 'scriptAbi')
{
    Write-CueJson $contract @{ identity = $identity.Replace("$field=", "$field=other"); targets = $targets }
    Assert-CuePartsRejected 'changed since'
}
foreach ($invalid in '../Cue.Other', 'cue.memory')
{
    Write-CueJson $contract @{ identity = $identity; targets = $targets + $invalid }
    Assert-CuePartsRejected 'Invalid staged library target'
}
Write-CueJson $contract @{ identity = $identity; targets = $targets }
$library = Join-Path $release 'Lib/Windows/x64/Release/Cue.Memory.lib'
[IO.File]::WriteAllText($library, 'modified')
Assert-CuePartsRejected 'changed since'
[IO.File]::Delete($library)
Assert-CuePartsRejected 'number of staged Release libraries'
Write-Host 'SDK part validation passed'

param(
    [Parameter(Mandatory)][string]$PackageDirectory,
    [Parameter(Mandatory)][string]$Tag,
    [Parameter(Mandatory)][ValidatePattern('^[0-9a-f]{40}$')][string]$Commit,
    [Parameter(Mandatory)][ValidatePattern('^[0-9a-fA-F]{64}$')][string]$ManifestHash,
    [Parameter(Mandatory)][string]$SigningKeyFile
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../Scripts/PackageCommon.ps1')

# Hash は梱包 Job の出力から受け取り、ダウンロードしたファイルだけで正しさを判断しない
$root = Assert-CuePlainPath $PackageDirectory
$file = Assert-CuePlainPath (Join-Path $root 'engine-release.json')
if ((Test-Path -LiteralPath "$file.sig") -or (Get-Item -LiteralPath $file).Length -gt 262144)
{
    throw 'Expected an unsigned Engine manifest'
}
$bytes = [IO.File]::ReadAllBytes($file)
if ([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)) -ine $ManifestHash)
{
    throw 'Unexpected Engine manifest digest'
}
$manifest = ConvertFrom-CueManifestBytes $bytes
if ($manifest.buildId -cne $Commit) { throw 'Engine package was built from a different commit' }
$null = Get-CueReleaseFiles $manifest $root $Tag 'engine'
Protect-CueManifest $file $SigningKeyFile

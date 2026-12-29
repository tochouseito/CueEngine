param(
    [Parameter(Mandatory)][string]$PackageDirectory,
    [Parameter(Mandatory)][string]$Destination,
    [Parameter(Mandatory)][string]$Tag,
    [Parameter(Mandatory)][string]$Commit,
    [Parameter(Mandatory)][ValidatePattern('^[0-9a-f]{64}$')][string]$ManifestHash
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../Scripts/PackageCommon.ps1')

# 同じ実行で梱包した SDK だけを展開し、署名前のファイルをユーザーのインストール先へ混ぜない
$root = Assert-CuePlainPath $PackageDirectory
$target = Assert-CuePlainPath $Destination
if (Test-Path -LiteralPath $target) { throw 'The test SDK directory already exists' }
$bytes = [IO.File]::ReadAllBytes((Assert-CuePlainPath (Join-Path $root 'engine-release.json')))
if ([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)) -ine $ManifestHash)
{
    throw 'Test SDK manifest digest mismatch'
}
$manifest = ConvertFrom-CueManifestBytes $bytes
if ($manifest.buildId -cne $Commit) { throw 'Unexpected test SDK commit' }
$files = @(Get-CueReleaseFiles $manifest $root $Tag engine)
if ($manifest.schemaVersion -eq 1)
{
    [IO.Compression.ZipFile]::ExtractToDirectory($files[0], $target)
}
else
{
    # 各 Part のサイズ、順序、連結後のハッシュは Get-CueReleaseFiles で検証済み
    $temporary = Join-Path $root ([Guid]::NewGuid().ToString('N') + '.zip')
    $zip = [IO.FileStream]::new($temporary, [IO.FileMode]::CreateNew, [IO.FileAccess]::ReadWrite,
        [IO.FileShare]::None, 1048576, [IO.FileOptions]::DeleteOnClose)
    try
    {
        foreach ($path in $files)
        {
            $part = [IO.File]::OpenRead($path)
            try { $part.CopyTo($zip) } finally { $part.Dispose() }
        }
        $zip.Position = 0
        [IO.Compression.ZipFile]::ExtractToDirectory($zip, $target)
    }
    finally { $zip.Dispose() }
}

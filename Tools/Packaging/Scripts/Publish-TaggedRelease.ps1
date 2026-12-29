param(
    [Parameter(Mandatory)][string]$Tag,
    [Parameter(Mandatory)][string]$PackageDirectory,
    [Parameter(Mandatory)][string]$Repository,
    [Parameter(Mandatory)][string]$PublisherPublicKeyFile
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'PackageCommon.ps1')
& (Join-Path $PSScriptRoot 'Test-ReleaseTag.ps1') -Tag $Tag
if ($Repository -cnotmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') { throw 'Invalid release repository' }
$root = Assert-CuePlainPath $PackageDirectory
$product = if ($Tag.StartsWith('engine-v', [StringComparison]::Ordinal)) { 'engine' } else { 'hub' }
$manifestFile = Join-Path $root "$product-release.json"
$manifest = Read-CueSignedManifest $manifestFile $PublisherPublicKeyFile
foreach ($name in @($manifestFile, ($manifestFile + '.sig')))
{
    if (-not (Test-Path -LiteralPath $name -PathType Leaf)) { throw 'A signed release asset is missing' }
}
$assets = @($manifestFile, ($manifestFile + '.sig')) + @(Get-CueReleaseFiles $manifest $root $Tag $product)

# 一度公開した Tag の Asset を差し替えない。失敗した Draft も明示確認なしに上書きしない
$previous = & gh release view $Tag --repo $Repository --json tagName 2>$null
if ($LASTEXITCODE -eq 0) { throw 'This release already exists; do not replace an existing version' }
$notesFile = Join-Path $root 'release-notes.md'
$notes = "CueEngine $product $($manifest.version)`n`nTag: $Tag`n`n"
$notes += '配布物、Manifest、署名を同じ Release として公開する。利用手順と既知の制約は同じ Tag の Docs を参照。'
[IO.File]::WriteAllText($notesFile, $notes, [Text.UTF8Encoding]::new($false))
$isPreview = $manifest.version.Split('+')[0].Contains('-')
# 多数の絶対 Path を一度に渡して Windows の Command line 上限を超えないようにする
$isMultipart = $product -eq 'engine' -and $manifest.schemaVersion -eq 2
$initialAssets = if ($isMultipart) { @($manifestFile, ($manifestFile + '.sig')) } else { $assets }
$arguments = @('release', 'create', $Tag) + $initialAssets + @('--repo', $Repository, '--verify-tag', '--draft', '--title', "$product $($manifest.version)", '--notes-file', $notesFile)
if ($isPreview) { $arguments += '--prerelease' }
& gh @arguments
if ($LASTEXITCODE -ne 0) { throw 'Draft release creation failed; no public release was completed' }
if ($isMultipart)
{
    # File を個別に添付し、Upload 失敗時は公開せず Draft を診断用に残す
    foreach ($asset in $assets[2..($assets.Count - 1)])
    {
        & gh release upload $Tag $asset --repo $Repository
        if ($LASTEXITCODE -ne 0) { throw 'A package part upload failed; release remains a draft' }
    }
}
$previewArgument = '--prerelease=' + $isPreview.ToString().ToLowerInvariant()
$latestArgument = '--latest=' + ($product -eq 'engine' -and -not $isPreview).ToString().ToLowerInvariant()
& gh release edit $Tag --repo $Repository --draft=false $previewArgument $latestArgument
if ($LASTEXITCODE -ne 0) { throw 'Release remains a draft; public completion was not confirmed' }
Write-Output "Published $Repository $Tag"

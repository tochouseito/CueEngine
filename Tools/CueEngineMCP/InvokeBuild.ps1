param(
    [ValidateSet('Debug', 'Development', 'Release')]
    [string]$Configuration,
    [string]$GameProject
)

# コンソールから切り離されたワーカーでは Windows の既定コードページが選ばれる場合がある
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$OutputEncoding = [Console]::OutputEncoding
& (Join-Path $PWD 'scripts/codex_build.ps1') @PSBoundParameters
exit $LASTEXITCODE

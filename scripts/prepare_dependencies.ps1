param(
    [string]$VcpkgRoot = $env:VCPKG_ROOT,
    [string]$InstallRoot,
    [string]$WorkingRoot
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'vcpkg_environment.ps1')
$env:VCPKG_ROOT = get_vcpkg_root -Root $VcpkgRoot
$repositoryRoot = Split-Path -Parent $PSScriptRoot

# Program Files の Tool 配置に Download／Cache を書き込まない
$env:VCPKG_DOWNLOADS = Join-Path $repositoryRoot 'out/vcpkg/downloads'
$env:VCPKG_DEFAULT_BINARY_CACHE = Join-Path $repositoryRoot 'out/vcpkg/binary-cache'
New-Item -ItemType Directory -Force -Path $env:VCPKG_DOWNLOADS, $env:VCPKG_DEFAULT_BINARY_CACHE | Out-Null

# 検証用の依存物を既存の開発ツリーと分離する。配置を省略した場合は既存の Preset を使える位置を保つ
if (!$InstallRoot) { $InstallRoot = Join-Path $repositoryRoot 'ThirdParty/vcpkg_installed' }
$install = @('install', '--triplet', 'x64-windows', "--x-manifest-root=$repositoryRoot/ThirdParty",
    "--x-install-root=$([IO.Path]::GetFullPath($InstallRoot))")
if ($WorkingRoot) {
    $work = [IO.Path]::GetFullPath($WorkingRoot)
    $install += @("--x-buildtrees-root=$work/buildtrees", "--x-packages-root=$work/packages")
}
& (Join-Path $env:VCPKG_ROOT 'vcpkg.exe') @install
exit $LASTEXITCODE

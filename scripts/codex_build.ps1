param(
    [ValidateSet('Debug', 'Development', 'Release')]
    [string]$Configuration = 'Debug',
    [string]$GameProject,
    [string]$GamePlatform,
    [string]$GameArchitecture,
    [switch]$AppOnly,
    [ValidatePattern('^Cue[A-Za-z0-9_.-]+(,Cue[A-Za-z0-9_.-]+)*$')]
    [string[]]$Target,
    [switch]$AllTests
)

$ErrorActionPreference = 'Stop'
if (($AppOnly -and ($Target -or $AllTests)) -or ($Target -and $AllTests))
{
    throw '-AppOnly, -Target and -AllTests cannot be combined'
}
. (Join-Path $PSScriptRoot 'vcpkg_environment.ps1')
$env:VCPKG_ROOT = get_vcpkg_root
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$buildPreset = "windows-vs2026-$($Configuration.ToLowerInvariant())"
# 明示した Project だけを Configure へ渡す。未指定時は Preset の未選択値を使う
$configureArguments = @('--preset', 'windows-vs2026')
# 公開用の Debug Job も明示的に -AllTests を渡し、他の Job や通常開発に影響させない
if ($AllTests)
{
    $configureArguments += '-DBUILD_TESTING=ON'
}
if ($PSBoundParameters.ContainsKey('GameProject'))
{
    if ([string]::IsNullOrWhiteSpace($GameProject))
    {
        $configureArguments += '-DCUE_GAME_PROJECT='
    }
    else
    {
        $resolvedProject = (Resolve-Path -LiteralPath $GameProject -ErrorAction Stop).Path
        $configureArguments += "-DCUE_GAME_PROJECT=$resolvedProject"
    }
}
# 出力対象は Build 要求として渡す。未対応値も CMake の登録情報で診断し、Native 値へ置き換えない
if ($PSBoundParameters.ContainsKey('GamePlatform'))
{
    $configureArguments += "-DCUE_GAME_PLATFORM=$GamePlatform"
}
if ($PSBoundParameters.ContainsKey('GameArchitecture'))
{
    $configureArguments += "-DCUE_GAME_ARCHITECTURE=$GameArchitecture"
}

Push-Location -LiteralPath $repositoryRoot
try
{
    cmake @configureArguments
    if ($LASTEXITCODE -ne 0)
    {
        exit $LASTEXITCODE
    }

    $buildArguments = @('--build', '--preset', $buildPreset)
    if ($AppOnly)
    {
        $buildArguments += @('--target', 'Cue.GameAppPackage')
    }
    elseif ($Target)
    {
        # pwsh -File でも複数の Target を指定できるようにする
        $buildArguments += '--target'
        $buildArguments += $Target -split ','
    }
    elseif ($AllTests)
    {
        $buildArguments += @('--target', 'CueAllTests')
    }
    elseif (!$GameProject)
    {
        # CueEditorHost から CuePlayHost と CueAssetCooker も依存関係に沿ってビルドする
        $buildArguments += @('--target', 'CueEditorHost')
    }
    cmake @buildArguments
    exit $LASTEXITCODE
}
finally
{
    Pop-Location
}

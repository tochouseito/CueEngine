param(
    [ValidateSet('Debug','Development','Release')][string]$Configuration = 'Debug',
    [string]$OutputDirectory,
    [switch]$SkipBuild,
    [string]$Filter,
    [ValidateRange(1, 8)][int]$Jobs = 1
)

# 同じ Build Tree のリンクと回帰試験を並行実行しない。結果は毎回別の場所へ保存する
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (!$OutputDirectory) {
    $OutputDirectory = Join-Path $root ('out/Regression/' + $Configuration + '-' + [guid]::NewGuid().ToString('N'))
}
$output = (New-Item -ItemType Directory -Path $OutputDirectory -ErrorAction Stop).FullName
$preset = 'windows-vs2026-' + $Configuration.ToLowerInvariant()
# テストからも SDK と Game App のビルドが起動する。途中で共有ヘッダーが変わると
# 同じ実行ファイルの中に新旧の構造体が混在するため、検証区間の入力差分を記録する
function Get-CueRegressionInputs {
    $paths = @('CMakeLists.txt', 'CMakePresets.json', 'Engine/Source', 'Engine/Shader', 'Engine/Tests', 'cmake')
    foreach ($item in Get-ChildItem -LiteralPath $paths -Recurse -File) {
        if ($item.FullName -match '[\\/](Build|Intermediate|obj|bin|out|\.vs)[\\/]') { continue }
        if ($item.Name -ne 'CMakeLists.txt' -and
            $item.Extension -notin @('.h','.hpp','.cpp','.inl','.cs','.hlsl','.hlsli','.cmake','.ps1','.json')) { continue }
        [IO.Path]::GetRelativePath($root, $item.FullName) + " " + $item.Length + " " + $item.LastWriteTimeUtc.Ticks
    }
}

Push-Location -LiteralPath $root
try {
    Write-Output "Results $output"
    $before = @(Get-CueRegressionInputs)
    if (!$SkipBuild) {
        & pwsh -NoProfile -File Tools/CueEngineMCP/InvokeBuild.ps1 -Configuration $Configuration *> "$output/build.log"
        if ($LASTEXITCODE) { throw "Build failed. See $output/build.log" }
    }
    $options = @('--preset', $preset)
    if ($Filter) { $options += @('-R', $Filter) }
    $plan = & ctest @options --show-only=json-v1 | ConvertFrom-Json
    if ($LASTEXITCODE -or !$plan.tests.Count) { throw 'Empty or unavailable CTest plan' }
    $plan.tests.name | Set-Content -LiteralPath "$output/plan.txt" -Encoding utf8
    & ctest @options -j $Jobs --no-tests=error --output-on-failure --output-junit "$output/tests.xml" *> "$output/tests.log"
    $result = $LASTEXITCODE
    [xml]$report = Get-Content -Raw -LiteralPath "$output/tests.xml"
    $passed = @{}
    foreach ($case in $report.testsuite.testcase) {
        if ($case.status -eq 'run' -and !$case.failure -and !$case.skipped) {
            $passed[$case.name] = $true
        }
    }
    # CTest で無効化されたものや途中終了で出力されなかったものも未確認に含める
    $unverified = @($plan.tests.name | Where-Object { !$passed.ContainsKey($_) })
    $changed = @(Compare-Object $before @(Get-CueRegressionInputs) | ForEach-Object { $_.InputObject })
    if ($changed.Count) {
        $changed | Set-Content -LiteralPath "$output/changed-inputs.txt" -Encoding utf8
        Write-Warning 'Build inputs changed. Rebuild and repeat this selection after editing has finished.'
    }
    [ordered]@{
        configuration = $Configuration
        filter = $Filter
        inputsUnchanged = !$changed.Count
        selected = $plan.tests.Count
        passed = $passed.Count
        unverified = $unverified
        exitCode = $result
    } | ConvertTo-Json | Tee-Object -FilePath "$output/summary.json"
    if ($result -or $unverified.Count -or $changed.Count) { exit 1 }
}
finally {
    Pop-Location
}

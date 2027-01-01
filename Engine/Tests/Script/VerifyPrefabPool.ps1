param(
    [Parameter(Mandatory)][string]$App
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $App).Path
$settings = Get-Content -LiteralPath (Join-Path $root 'GameStartup.cueapp') -Raw
if ($settings -notmatch '(?m)^projectId=330a1000-a0b1-4c25-86d9-000000000000\r?$') {
    throw 'Use the packaged PrefabPool sample.'
}

# 検証レポートは配布物の外に置き、実際に描画へ渡った個体数と配置を照合する
$report = Join-Path ([IO.Path]::GetTempPath()) ("PrefabPool-" + [guid]::NewGuid().ToString('N') + ".txt")
$process = Start-Process -FilePath (Join-Path $root 'PrefabPool.exe') -WorkingDirectory $root -WindowStyle Hidden `
    -ArgumentList @('--frames', '180', '--validation-report', ('"' + $report + '"')) -PassThru
if (!$process.WaitForExit(90000)) {
    $process.Kill()
    throw 'PrefabPool timed out.'
}
if ($process.ExitCode -ne 0) {
    throw "PrefabPool exited with $($process.ExitCode), pid=$($process.Id)"
}

$metrics = Get-Content -LiteralPath $report -Raw | ConvertFrom-StringData
if ($metrics.normalShutdown -ne 'true' -or $metrics.hasCamera -ne 'true' -or
    $metrics.peakMeshCount -ne '2' -or $metrics.meshCount -ne '2') {
    throw "Unexpected rendering result in $report"
}
# 検証モードはログを出さない。初期位置から再取得後の位置への変化は、Script 内の全チェックを通った場合だけ起きる
$initial = $metrics.initialWorld -split ','
$final = $metrics.finalWorld -split ','
if ($initial.Count -ne 16 -or $final.Count -ne 16 -or
    $initial[12] -ne '-1' -or $initial[13] -ne '0' -or $final[12] -ne '-1' -or $final[13] -ne '1') {
    throw "Missing returned and reused pod in $report"
}
"PrefabPool passed, peak=$($metrics.peakMeshCount) final=$($metrics.meshCount) left=(-1,0)->(-1,1) report=$report"

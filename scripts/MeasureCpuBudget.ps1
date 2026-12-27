param(
    [Parameter(Mandatory)][string]$Probe,
    [Parameter(Mandatory)][string]$Capture,
    [Parameter(Mandatory)][string]$CsvExport,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [ValidateRange(1, 20)][int]$Trials = 3
)

# 計測中に生成した PID と接続先が一致する場合だけ TracyX を接続する
$ErrorActionPreference = 'Stop'
$probePath = (Resolve-Path -LiteralPath $Probe).Path
$capturePath = (Resolve-Path -LiteralPath $Capture).Path
$exportPath = (Resolve-Path -LiteralPath $CsvExport).Path
if ([IO.Path]::GetFileName($probePath) -ne 'CueCpuBudgetTimingProbe.exe') {
    throw 'Expected CueCpuBudgetTimingProbe.exe'
}
$folder = (New-Item -ItemType Directory -Path $OutputDirectory).FullName
$rows = @()
$times = @{ direct = @(); paged = @() }
for ($trial = 1; $trial -le $Trials; ++$trial) {
    $modes = if ($trial % 2) { 'direct', 'paged' } else { 'paged', 'direct' }
    foreach ($mode in $modes) {
        $name = Join-Path $folder "$mode-$trial"
        $redirect = @{ RedirectStandardError = "$name.stderr"; RedirectStandardOutput = "$name.stdout" }
        $process = Start-Process -FilePath $probePath -ArgumentList "--$mode" -WindowStyle Hidden -PassThru @redirect
        try {
            $deadline = [DateTime]::UtcNow.AddSeconds(15)
            while (!$process.HasExited -and !((Get-Content "$name.stderr" -Raw) -match 'READY')) {
                if ([DateTime]::UtcNow -gt $deadline) {
                    throw "Probe did not initialize: $name"
                }
                Start-Sleep -Milliseconds 100
            }
            if ($process.HasExited) {
                throw (Get-Content "$name.stderr" -Raw)
            }
            $listener = Get-NetTCPConnection -State Listen -LocalPort 8086
            if ($process.HasExited -or $listener.OwningProcess -ne $process.Id) {
                throw 'Port 8086 does not belong to this probe'
            }
            & $capturePath -a 127.0.0.1 -p 8086 -s 20 -o "$name.tracy" > "$name.capture" 2>&1
            if ($LASTEXITCODE -or !$process.WaitForExit(15000) -or $process.ExitCode) {
                throw "Capture failed: $name"
            }
        }
        finally {
            if (!$process.HasExited) {
                $process.Kill()
                $process.WaitForExit()
            }
            $process.Dispose()
        }

        # 欠落した標本を成功扱いしない。時間は CSV の Zone から再集計する
        & $exportPath -u "$name.tracy" > "$name.csv"
        if ($LASTEXITCODE) {
            throw "CSV export failed: $name"
        }
        $samples = @(Import-Csv "$name.csv" | Where-Object name -eq 'CpuBudget.WorldUpdate' |
            ForEach-Object { [long]$_.exec_time_ns } | Sort-Object)
        if ($samples.Count -ne 600) {
            throw "Expected 600 WorldUpdate samples in $name, got $($samples.Count)"
        }
        $times[$mode] += $samples
        $summary = (Get-Content "$name.stdout" -Raw).Trim()
        if ($summary -notmatch "^CueCpuProbe1 mode=$mode entities=1024 frames=600 allocations=(\d+) reuse=(\d+) peak=(\d+) retained=(\d+) final=0 ") {
            throw "Unexpected result: $summary"
        }
        $rows += [pscustomobject]@{
            mode = $mode
            trial = $trial
            allocations = $Matches[1]
            reuse = $Matches[2]
            peak = $Matches[3]
            retained = $Matches[4]
            final = 0
            medianNs = ($samples[299] + $samples[300]) / 2.0
            p95Ns = $samples[569]
        }
        Write-Output $summary
        $rows | Export-Csv (Join-Path $folder 'Results.csv')
    }
}
$rows | Format-Table

# 各試行の中央値を平均せず、同一条件の全 Zone から中央値と p95 を算出する
$combined = foreach ($mode in 'direct','paged') {
    $sorted = @($times[$mode] | Sort-Object)
    $middle = [int]($sorted.Count / 2)
    [pscustomobject]@{
        mode = $mode
        samples = $sorted.Count
        medianNs = ($sorted[$middle - 1] + $sorted[$middle]) / 2.0
        p95Ns = $sorted[[int][Math]::Ceiling($sorted.Count * 0.95) - 1]
    }
}
$combined | Export-Csv (Join-Path $folder 'Combined.csv')
$combined | Format-Table

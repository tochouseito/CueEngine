param(
    [Parameter(Mandatory)][string]$Build,
    [Parameter(Mandatory)][string]$Project,
    [Parameter(Mandatory)][string]$Capture,
    [Parameter(Mandatory)][string]$CsvExport,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [ValidateRange(1,12)][int]$Trials = 3,
    [ValidateSet('Debug','Development')][string]$Configuration = 'Development'
)
$ErrorActionPreference = 'Stop'
$tester = (Resolve-Path "$Build/Engine/Tests/$Configuration/CueScriptPlayTests.exe").Path
$player = (Resolve-Path "$Build/bin/$Configuration/CuePlayHost.exe").Path
$module = (Resolve-Path "$Project/Build/Windows/x64/$Configuration/Runtime/M26SceneCheckGame.dll").Path
$scene = (Resolve-Path "$Project/Content/Scenes/Start.cuescene").Path
$destination = (New-Item -ItemType Directory -Path $OutputDirectory -ErrorAction Stop).FullName
$exe = (Resolve-Path -LiteralPath $Capture).Path
$csv = (Resolve-Path -LiteralPath $CsvExport).Path
if ([IO.Path]::GetFileName($exe) -ne 'tracy-capture.exe' -or [IO.Path]::GetFileName($csv) -ne 'tracy-csvexport.exe') {
    throw 'Use TracyX capture and csvexport'
}
# 接続先を今回起動した Play 子のローカルポートに限定する。Debug Play は同じ試験の後半で独立して検証する
for ($i=1; $i -le $Trials; ++$i) {
    $name = Join-Path $destination "play-$i"
    $child = $null
    $listener = $null
    $arguments = '--scene-lifecycle "{0}" "{1}" "{2}"' -f $player,$module,$scene
    $probe = Start-Process -FilePath $tester -ArgumentList $arguments -WindowStyle Hidden -PassThru -RedirectStandardError "$name.stderr"
    $limit = [DateTime]::UtcNow.AddSeconds(5)
    do {
        $child = Get-CimInstance -ClassName Win32_Process -Filter "ParentProcessId=$($probe.Id) AND Name='CuePlayHost.exe'" |
            Where-Object { $_.ExecutablePath -eq $player } | Select-Object -First 1
        if ($child) {
            $listener = Get-NetTCPConnection -OwningProcess $child.ProcessId -State Listen -ErrorAction SilentlyContinue |
                Where-Object { $_.LocalAddress -in @('127.0.0.1','::1') -and $_.LocalPort -ge 8086 -and $_.LocalPort -lt 8150 } |
                Sort-Object LocalPort | Select-Object -First 1
        }
        if (!$listener) { Start-Sleep -Milliseconds 50 }
    } while (!$listener -and !$probe.HasExited -and [DateTime]::UtcNow -lt $limit)
    if (!$listener -or $probe.HasExited) { throw "Cannot identify the Play listener. See $name.stderr" }
    & $exe -a 127.0.0.1 -p $listener.LocalPort -s 10 -o "$name.tracy" *> "$name.capture"
    if ($LASTEXITCODE -or !$probe.WaitForExit(45000) -or $probe.ExitCode) { throw "Play or capture failed. See $name.stderr and $name.capture" }
    & $csv -u "$name.tracy" > "$name.zones.csv"
    if ($LASTEXITCODE) { throw 'CPU export failed' }
    & $csv -m "$name.tracy" > "$name.messages.csv"
    if ($LASTEXITCODE) { throw 'Message export failed' }
    Write-Output "Trial $i from $($child.ProcessId) stored at $name"
}

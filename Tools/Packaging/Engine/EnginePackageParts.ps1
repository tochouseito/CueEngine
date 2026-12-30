# Development 側も Configure 時に決まった製品用の Target と ABI を控える。
# 別 Runner にビルドツリーの絶対パスを引き渡さず、結合時は固定名からパスを組み直す。
function Read-CueGameLibraryPlan([string]$BuildRoot, [string]$PartsDirectory, [string]$Version,
    [string]$BuildId, [int]$SdkAbi)
{
    $sources = [ordered]@{}
    if ($PartsDirectory)
    {
        $contractFile = Assert-CuePlainPath (Join-Path $PartsDirectory 'Development/GameLibraries.json')
        $contract = [IO.File]::ReadAllText($contractFile) | ConvertFrom-Json
        $identity = $contract.identity
        $root = Assert-CuePlainPath (Join-Path $PartsDirectory 'Release/payload/Lib/Windows/x64/Release')
        $record = Join-Path $root 'Libraries.txt'
        foreach ($target in $contract.targets)
        {
            if ($target -isnot [string] -or $target -cnotmatch '\A[A-Za-z][A-Za-z0-9_.]+\z' -or $sources.Contains($target))
            {
                throw "Invalid staged library target: $target"
            }
            $sources.Add($target, (Join-Path $root "$target.lib"))
        }
        if (@(Get-ChildItem -LiteralPath $root -Force).Count -ne ($sources.Count + 1))
        {
            throw 'Unexpected number of staged Release libraries'
        }
    }
    else
    {
        $root = Join-Path $BuildRoot 'GameLibraries'
        $identity = [IO.File]::ReadAllText((Assert-CuePlainPath (Join-Path $root 'Identity.txt')))
        $record = Join-Path $root 'BuiltRelease.txt'
        $list = Assert-CuePlainPath (Join-Path $root 'Release.txt')
        foreach ($line in [IO.File]::ReadAllLines($list))
        {
            if ($line -cnotmatch '^([A-Za-z][A-Za-z0-9_.]+)=(.+\.lib)$') { throw "Invalid archive entry: $line" }
            $target = $Matches[1]
            $source = [IO.Path]::GetFullPath($Matches[2])
            if ($sources.Contains($target) -or !$source.StartsWith(($BuildRoot.TrimEnd('\') + '\'), [StringComparison]::OrdinalIgnoreCase) -or
                [IO.Path]::GetFileName((Split-Path -Parent $source)) -cne 'Release')
            {
                throw "Unexpected game library: $target"
            }
            $sources.Add($target, $source)
        }
    }
    if ($identity -isnot [string] -or !$identity.Contains("`nversion=$Version`nbuildId=$BuildId`nsdkAbi=$SdkAbi`n") -or
        !$identity.Contains("`nconfiguration=Release`nplatform=Windows`narchitecture=x64`n"))
    {
        throw 'Game library identity does not match the SDK'
    }
    foreach ($required in 'Cue.GameHost.Windows', 'Cue.Script', 'Cue.Memory')
    {
        if (!$sources.Contains($required)) { throw "Missing game library: $required" }
    }
    return [pscustomobject]@{ Identity = $identity; Sources = $sources; Record = $record }
}

function Copy-CueGameLibraries($Plan, [string]$Payload)
{
    $destination = Join-Path $Payload 'Lib/Windows/x64/Release'
    [void][IO.Directory]::CreateDirectory($destination)
    $libraries = [Text.StringBuilder]::new($Plan.Identity)
    foreach ($target in $Plan.Sources.Keys)
    {
        $file = Join-Path $destination "$target.lib"
        [IO.File]::Copy((Assert-CuePlainPath $Plan.Sources[$target]), $file, $false)
        $hash = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant()
        [void]$libraries.Append("$target=$hash`n")
    }
    # Release 生成時の記録と、梱包する実物を照合する。別 ABI・コンパイラや古い出力も拒否する
    $record = Assert-CuePlainPath $Plan.Record
    if ([IO.File]::ReadAllText($record) -cne $libraries.ToString())
    {
        throw 'Release libraries or SDK identity changed since the last CueGameLibraries build'
    }
    [IO.File]::Copy($record, (Join-Path $destination 'Libraries.txt'), $false)
}

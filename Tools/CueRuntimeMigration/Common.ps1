#requires -Version 7.4
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$encoding = [Text.UTF8Encoding]::new($false, $true)

# 退避・復旧はローカルの実ディレクトリに限り、リンクを介して対象外のファイルを扱わない
function Resolve-RealPath([string]$Path) {
    $full = (Resolve-Path -LiteralPath $Path -ErrorAction Stop).ProviderPath
    $current = $full
    while ($current) {
        if ([IO.File]::GetAttributes($current) -band [IO.FileAttributes]::ReparsePoint) {
            throw "Link or junction is not supported: $current"
        }
        $current = [IO.Path]::GetDirectoryName($current)
    }
    return [IO.Path]::TrimEndingDirectorySeparator($full)
}

function Resolve-NewDirectory([string]$Path) {
    $full = [IO.Path]::TrimEndingDirectorySeparator($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path))
    $leaf = [IO.Path]::GetFileName($full)
    if (!$leaf -or $leaf.IndexOfAny([IO.Path]::GetInvalidFileNameChars()) -ge 0 -or $leaf -match '[. ]$') {
        throw "Invalid directory name: $Path"
    }
    $parent = Resolve-RealPath ([IO.Path]::GetDirectoryName($full))
    if (![IO.Directory]::Exists($parent) -or (Test-Path -LiteralPath $full)) {
        throw "Choose a new, unused directory: $full"
    }
    return [IO.Path]::Combine($parent, $leaf)
}

function Assert-IndependentPaths([string]$First, [string]$Second) {
    $sep = [IO.Path]::DirectorySeparatorChar
    if (($First + $sep).StartsWith($Second + $sep, [StringComparison]::OrdinalIgnoreCase) -or
        ($Second + $sep).StartsWith($First + $sep, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Directories must be disjoint: $First and $Second"
    }
}

function Join-ProjectPath([string]$Base, [string]$Relative) {
    if (!$Relative -or $Relative -match '(^|/)\.{0,2}(/|$)|[:\\"|<>?*;]|[. ](/|$)|[\x00-\x1F]') {
        throw "Invalid project path: $Relative"
    }
    return [IO.Path]::GetFullPath([IO.Path]::Combine($Base, $Relative))
}

function Read-CueSettings([string]$Path) {
    $settings = [ordered]@{}
    foreach ($line in [IO.File]::ReadAllLines($Path, $encoding)) {
        if ($line -match '^\s*(#|$)') {
            continue
        }
        if ($line -notmatch '^\s*([^=]+?)\s*=\s*(.+?)\s*$') {
            throw "Malformed setting: $Path $line"
        }
        $key = $Matches[1]
        $value = $Matches[2]
        if ($settings.Contains($key) -or !$value.Trim()) {
            throw "Duplicate or empty setting: $Path $key"
        }
        $settings.Add($key, $value)
    }
    return $settings
}

# Git メタデータや生成ディレクトリを除く。サブモジュール内の実データと空ディレクトリは保持する
function Get-ProjectEntries([string]$Base, [string]$Directory, [bool]$Filter) {
    foreach ($entry in (Get-ChildItem -LiteralPath $Directory -Force | Sort-Object Name)) {
        if ($Filter -and ($entry.Name -in '.git', '.vs' -or
            ($Directory -eq $Base -and $entry.Name -in 'Build', 'Intermediate'))) {
            continue
        }
        if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw "Link or junction is not supported: $($entry.FullName)"
        }
        $relative = [IO.Path]::GetRelativePath($Base, $entry.FullName).Replace('\', '/')
        $digest = if (!$entry.PSIsContainer) { (Get-FileHash -LiteralPath $entry.FullName).Hash } else { '' }
        [pscustomobject]@{ Path = $relative; Hash = $digest }
        if ($entry.PSIsContainer) {
            Get-ProjectEntries $Base $entry.FullName $Filter
        }
    }
}

function Copy-ProjectEntries([string]$From, [string]$To, [object[]]$Entries) {
    [void][IO.Directory]::CreateDirectory($To)
    foreach ($entry in $Entries) {
        $target = Join-ProjectPath $To $entry.Path
        if (!$entry.Hash) {
            [void][IO.Directory]::CreateDirectory($target)
            continue
        }
        $origin = Join-ProjectPath $From $entry.Path
        [IO.File]::Copy($origin, $target, $false)
        if ((Get-FileHash -LiteralPath $target).Hash -cne $entry.Hash) {
            throw "Source changed during copy: $origin"
        }
    }
}

# 成功するまで最終パスを作らない。失敗時は生成した専用の一時領域だけ回収する
function Publish-ProjectCopy([string]$Target, [scriptblock]$WriteFiles) {
    $parent = [IO.Path]::GetDirectoryName($Target)
    $name = '.cue-migration-' + [guid]::NewGuid().ToString('N')
    $stage = [IO.Path]::Combine($parent, $name)
    if (Test-Path -LiteralPath $stage) {
        throw 'Staging directory already exists'
    }
    [void][IO.Directory]::CreateDirectory($stage)
    try {
        & $WriteFiles $stage
        [IO.Directory]::Move($stage, $Target)
    } finally {
        if ([IO.Directory]::Exists($stage) -and (Resolve-RealPath $stage) -ceq [IO.Path]::Combine($parent, $name)) {
            Remove-Item -LiteralPath $stage -Force -Recurse
        }
    }
}

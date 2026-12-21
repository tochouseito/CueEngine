param(
    [Parameter(Mandatory)][string]$ShaderRoot,
    [Parameter(Mandatory)][string]$DxcExecutable,
    [Parameter(Mandatory)][string]$OutputManifest,
    [Parameter(Mandatory)][ValidateSet('Debug', 'Development', 'Release')][string]$Configuration)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$utf8 = [Text.UTF8Encoding]::new($false, $true)
$assetIdPattern = '^[a-f0-9]{8}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{12}$'
$cacheNamePattern = '^[a-f0-9]{8}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{12}(?:-[A-F0-9]{64}\.dxil|\.key)$'
$maxDxilSize = 16 * 1024 * 1024

# Cache や Manifest を Link 先へ公開しない。CMake が検証した生成先 Directory からだけ作る
function Assert-CueOutputPath([string]$Path)
{
    $entry = [IO.FileInfo]::new($Path)
    $attributes = $entry.Attributes
    if ([int]$attributes -ne -1 -and $attributes.HasFlag([IO.FileAttributes]::ReparsePoint))
    {
        throw "Shader Cook output is a reparse point: $Path"
    }
}

# DXBC Container の範囲と DXIL Part を確認し、壊れた Cache を製品 Pack に渡さない
function Test-CueDxil([string]$Path)
{
    $file = [IO.FileInfo]::new($Path)
    if (-not $file.Exists -or $file.Length -lt 44 -or $file.Length -gt $maxDxilSize)
    {
        return $false
    }
    $bytes = [IO.File]::ReadAllBytes($Path)
    if ([Text.Encoding]::ASCII.GetString($bytes, 0, 4) -cne 'DXBC' -or
        [BitConverter]::ToUInt32($bytes, 24) -ne $bytes.Length)
    {
        return $false
    }
    $count = [BitConverter]::ToUInt32($bytes, 28)
    $tableEnd = 32L + 4L * $count
    if ($count -eq 0 -or $tableEnd -gt $bytes.Length) { return $false }
    $hasDxil = $false
    for ($index = 0; $index -lt $count; ++$index)
    {
        $offset = [long][BitConverter]::ToUInt32($bytes, 32 + 4 * $index)
        if ($offset -lt $tableEnd -or $offset -gt $bytes.Length - 8) { return $false }
        $length = [BitConverter]::ToUInt32($bytes, [int]($offset + 4))
        if ($length -gt $bytes.Length - $offset - 8) { return $false }
        if ([Text.Encoding]::ASCII.GetString($bytes, [int]$offset, 4) -ceq 'DXIL' -and $length -gt 0)
        {
            $hasDxil = $true
        }
    }
    return $hasDxil
}

# 内容変更時だけ File を入れ替え、途中まで書いた Manifest や Cache 索引を公開しない
function Publish-CueShaderText([string]$Path, [string]$Text)
{
    Assert-CueOutputPath $Path
    if ([IO.File]::Exists($Path) -and
        [string]::Equals([IO.File]::ReadAllText($Path), $Text, [StringComparison]::Ordinal)) { return }
    $temporary = "$Path.$([Guid]::NewGuid().ToString('N')).tmp"
    try
    {
        [IO.File]::WriteAllText($temporary, $Text, $utf8)
        [IO.File]::Move($temporary, $Path, $true)
    }
    finally { [IO.File]::Delete($temporary) }
}

# DXC の終了状態と診断を関連するエントリーポイントに結び付ける
function Invoke-CueShaderTool([string]$Operation, [string]$Key, [string[]]$Arguments, [string]$Output)
{
    $diagnostics = & $DxcExecutable @Arguments 2>&1
    # 前処理エラー時に DXC が成功コードを返す版でも、出力が得られた場合だけ次へ進む
    if ($LASTEXITCODE -ne 0 -or -not [IO.File]::Exists($Output))
    {
        throw "Shader Cook $Operation failed for $Key`n$($diagnostics -join "`n")"
    }
}

# 同じ Manifest の Cache は Process 間で直列化し、他の Cook と索引更新・回収を競合させない
function Open-CueShaderCacheLock([string]$Path)
{
    Assert-CueOutputPath $Path
    while ($true)
    {
        try { return [IO.File]::Open($Path, [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None) }
        catch [IO.IOException]
        {
            # Windows の共有違反だけが別 Cooker の終了待ちに相当する
            if (($_.Exception.HResult -band 0xffff) -ne 32) { throw }
            Start-Sleep -Milliseconds 100
        }
    }
}

# 差し替え直前の Manifest を読んだ Pack Maker のため、旧 DXIL の回収まで待機期間を置く
function Update-CueShaderCache([string[]]$PreviousArtifacts, [Collections.Generic.HashSet[string]]$Keep)
{
    $now = [DateTime]::UtcNow
    $cachePrefix = "$cache$([IO.Path]::DirectorySeparatorChar)"
    foreach ($path in $PreviousArtifacts)
    {
        if (-not $path -or -not $path.StartsWith($cachePrefix, [StringComparison]::OrdinalIgnoreCase))
        {
            continue
        }
        $name = $path.Substring($cachePrefix.Length)
        if ($name -cnotmatch $cacheNamePattern) { continue }
        $entry = [IO.FileInfo]::new((Join-Path $cache $name))
        if ($Keep.Add($entry.Name) -and $entry.Exists -and
            -not $entry.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint))
        {
            try { $entry.LastWriteTimeUtc = $now }
            catch [IO.IOException], [UnauthorizedAccessException] { }
        }
    }
    $expireAt = $now.AddDays(-1)
    foreach ($entry in [IO.DirectoryInfo]::new($cache).EnumerateFiles())
    {
        if ($entry.Name -cmatch $cacheNamePattern -and $entry.LastWriteTimeUtc -lt $expireAt -and
            -not $Keep.Contains($entry.Name) -and -not $entry.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint))
        {
            # 読み込み中や書き込み禁止の場合は次回以降に回収する
            try { $entry.Delete() }
            catch [IO.IOException], [UnauthorizedAccessException] { }
        }
    }
}

$ShaderRoot = [IO.Path]::GetFullPath($ShaderRoot)
$DxcExecutable = [IO.Path]::GetFullPath($DxcExecutable)
$OutputManifest = [IO.Path]::GetFullPath($OutputManifest)
$outputDirectory = [IO.Path]::GetDirectoryName($OutputManifest)
$cacheRoot = Join-Path $outputDirectory 'GameShaderCache'
$cache = Join-Path $cacheRoot ([IO.Path]::GetFileName($OutputManifest))
for ($parent = [IO.DirectoryInfo]::new($outputDirectory); $null -ne $parent; $parent = $parent.Parent)
{
    Assert-CueOutputPath $parent.FullName
}
Assert-CueOutputPath $cacheRoot
Assert-CueOutputPath $cache
Assert-CueOutputPath $OutputManifest
[IO.Directory]::CreateDirectory($cache) | Out-Null

$cacheLock = Open-CueShaderCacheLock (Join-Path $cache 'Cook.lock')
try
{
    $priorArtifacts = @()
    if ([IO.File]::Exists($OutputManifest) -and [IO.FileInfo]::new($OutputManifest).Length -lt 512 * 1024)
    {
        try { $priorArtifacts = @((Get-Content -Raw -LiteralPath $OutputManifest | ConvertFrom-Json -NoEnumerate).path) }
        catch { } # Cache の破損は Cook の再実行で修復する
    }

    # dxc.exe だけでなく、同じ固定 Package で使う Compiler と Validator が変わった場合も再 Cook する
    $dxcDirectory = [IO.Path]::GetDirectoryName($DxcExecutable)
    $toolHashes = foreach ($tool in @($DxcExecutable, (Join-Path $dxcDirectory 'dxcompiler.dll'),
            (Join-Path $dxcDirectory 'dxil.dll')))
    {
        (Get-FileHash -LiteralPath $tool -Algorithm SHA256).Hash
    }
    $variants = Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot 'GameShaderVariants.json') |
        ConvertFrom-Json -NoEnumerate
    $ids = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $keys = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $keep = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $entries = [Collections.Generic.List[object]]::new()
    $compiledCount = 0
    foreach ($variant in $variants)
    {
        if ($variant.id -cnotmatch $assetIdPattern -or $variant.id -ceq '00000000-0000-0000-0000-000000000000' -or
            $variant.file -cnotmatch '^Hlsl/[A-Za-z0-9_./-]+\.hlsl$' -or ($variant.file.Split('/') -contains '..') -or
            $variant.entry -cnotmatch '^[A-Za-z_][A-Za-z0-9_]*$' -or $variant.profile -cnotmatch '^(vs|ps|cs|ms|as)_6_[0-9]$')
        {
            throw "Invalid product Shader variant: $($variant.file), $($variant.entry), $($variant.profile)"
        }
        $defines = @()
        foreach ($define in $variant.defines)
        {
            if ($define -cnotmatch '^[A-Za-z_][A-Za-z0-9_]*(=[ -~]*)?$' -or $define.Contains('|'))
            {
                throw "Invalid product Shader Define: $define"
            }
            $defines += $define
        }
        # WARP 専用の PS は実行時の DX12ShaderCompiler と同じく Debug でも最適化する。
        # 未使用の分岐を除去してから検証し、モーション出力の有無によらずデバッグ情報は残す
        $warpPixel = $variant.profile.StartsWith('ps_') -and
            ($variant.entry -cin @('ps_default_material', 'ps_default_material_without_shadows') -or
             ($defines -cmatch '^CUE_WARP_'))
        $flags = if ($Configuration -eq 'Debug')
        {
            $optimization = if ($warpPixel) { '-O3' } else { '-Od' }
            @('-Zi', '-Qembed_debug', $optimization)
        }
        else { @('-O3') }
        $toolKey = "CueShaderCook1|$Configuration|$($flags -join '|')|$($toolHashes -join '|')"
        $key = "$($variant.file)|$($variant.entry)|$($variant.profile)|$($defines -join '|')"
        if (-not $ids.Add($variant.id) -or -not $keys.Add($key))
        {
            throw "Duplicate product Shader ID or variant key: $key"
        }
        $source = Join-Path $ShaderRoot $variant.file
        $nonce = [Guid]::NewGuid().ToString('N')
        $preprocessed = Join-Path $cache "$nonce.hlsl"
        $temporaryDxil = Join-Path $cache "$nonce.dxil"
        try
        {
            $common = @('-Ges', '-E', $variant.entry, '-T', $variant.profile)
            $preprocessArguments = $common + @('-I', [IO.Path]::GetDirectoryName($source), '-I', $ShaderRoot)
            foreach ($define in $defines) { $preprocessArguments += @('-D', $define) }
            $sourceHash = (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash
            Invoke-CueShaderTool 'preprocess' $key ($preprocessArguments + @('-P', '-Fi', $preprocessed, $source)) $preprocessed

            # Variant ごとの前処理結果で Include の変更を検知し、同じ Snapshot をそのままコンパイルする
            $preprocessedHash = (Get-FileHash -LiteralPath $preprocessed -Algorithm SHA256).Hash
            $keyBytes = $utf8.GetBytes("$toolKey`n$key`n$sourceHash`n$preprocessedHash")
            $inputHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($keyBytes))
            # 変更し続けても Variant ごとに一つの Cache 索引だけを持つ
            $cacheIndex = Join-Path $cache "$($variant.id).key"
            Assert-CueOutputPath $cacheIndex
            $dxil = $null
            if ([IO.File]::Exists($cacheIndex) -and [IO.FileInfo]::new($cacheIndex).Length -eq 129)
            {
                $record = [IO.File]::ReadAllText($cacheIndex)
                if ($record -cmatch '^([A-F0-9]{64})\n([A-F0-9]{64})$' -and $Matches[1] -ceq $inputHash)
                {
                    $digest = $Matches[2]
                    $candidate = Join-Path $cache "$($variant.id)-$digest.dxil"
                    Assert-CueOutputPath $candidate
                    if ((Test-CueDxil $candidate) -and
                        (Get-FileHash -LiteralPath $candidate -Algorithm SHA256).Hash -ceq $digest)
                    {
                        $dxil = $candidate
                    }
                }
            }
            if ($null -eq $dxil)
            {
                Invoke-CueShaderTool 'compile' $key ($common + $flags + @('-Fo', $temporaryDxil, $preprocessed)) $temporaryDxil
                if (-not (Test-CueDxil $temporaryDxil)) { throw "Invalid Shader DXIL output: $key" }
                $digest = (Get-FileHash -LiteralPath $temporaryDxil -Algorithm SHA256).Hash
                $dxil = Join-Path $cache "$($variant.id)-$digest.dxil"
                Assert-CueOutputPath $dxil
                if (-not [IO.File]::Exists($dxil) -or (Get-FileHash -LiteralPath $dxil -Algorithm SHA256).Hash -cne $digest)
                {
                    [IO.File]::Move($temporaryDxil, $dxil, $true)
                }
                Publish-CueShaderText $cacheIndex "$inputHash`n$digest"
                ++$compiledCount
            }
            $entries.Add([ordered]@{ id = $variant.id; key = $key; path = $dxil })
            [void]$keep.Add([IO.Path]::GetFileName($cacheIndex))
            [void]$keep.Add([IO.Path]::GetFileName($dxil))
        }
        finally
        {
            [IO.File]::Delete($preprocessed)
            [IO.File]::Delete($temporaryDxil)
        }
    }
    if ($entries.Count -eq 0) { throw 'Product Shader manifest has no variants' }

    # 全 Shader の準備が済むまで、前回の Pack 用 Manifest と参照先 DXIL を保持する
    $json = ConvertTo-Json -InputObject ($entries.ToArray()) -Depth 3 -Compress
    Publish-CueShaderText $OutputManifest "$json`n"
    try { Update-CueShaderCache $priorArtifacts $keep }
    catch [IO.IOException], [UnauthorizedAccessException] { }
    Write-Output "Shader Cook: $compiledCount compiled, $($entries.Count - $compiledCount) reused"
}
finally { $cacheLock.Dispose() }

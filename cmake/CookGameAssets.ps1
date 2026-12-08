param(
    [Parameter(Mandatory)][string]$ContentRoot,
    [Parameter(Mandatory)][string]$OutputFile,
    [Parameter(Mandatory)][string]$StartupScene,
    [Parameter(Mandatory)][string]$ToolCache,
    [string]$TargetPlatform = 'Windows',
    [string]$TargetArchitecture = 'x64',
    [switch]$PackStartupScene,
    [ValidateNotNullOrEmpty()][string]$ShaderManifest,
    [ValidateNotNullOrEmpty()][string]$DataTableCooker)

$ErrorActionPreference = 'Stop'
$texconvVersion = 'may2026'
$texconvUrl = "https://github.com/microsoft/DirectXTex/releases/download/$texconvVersion/texconv.exe"
$texconvSha256 = 'dcfdec10244e02cf5037fba089c55fb7e1326b1c8181742d77d15fa5cb5eef06'
$utf8 = [Text.UTF8Encoding]::new($false, $true)
$culture = [Globalization.CultureInfo]::InvariantCulture
$idPattern = '^[a-f0-9]{8}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{12}$'
$nilId = '00000000-0000-0000-0000-000000000000'
$whitespace = [char[]]" `t`r"
$maxDdsSize = 148L + 256 * 1024 * 1024
$maxSceneSize = 4 * 1024 * 1024
$maxIndexedDependencies = 2 * 65536
# AssetPack.cpp の Shader 上限と同じにし、Pack を生成する前に容量を検証する
$maxShaderKeySize = 4096
$maxShaderBytecodeSize = 16 * 1024 * 1024
$maxTotalShaderSize = 64 * 1024 * 1024
$maxDataTableSize = 4 * 1024 * 1024
$maxTotalDataTableSize = 64 * 1024 * 1024
$textureCacheHeaderSize = 64

if ($TargetPlatform -cne 'Windows' -or $TargetArchitecture -cne 'x64')
{
    throw "Asset Cook target is unsupported: $TargetPlatform/$TargetArchitecture"
}
if ($ShaderManifest -and -not $PackStartupScene)
{
    throw '-ShaderManifest requires -PackStartupScene'
}

# PNG の IHDR から Texture2D の寸法だけを先に調べ、BC の制約を満たすか判断する
function Get-CuePngExtent([string]$File)
{
    $header = [byte[]]::new(24)
    $stream = [IO.File]::OpenRead($File)
    try { $stream.ReadExactly($header, 0, $header.Length) }
    finally { $stream.Dispose() }
    if ([Convert]::ToHexString($header, 0, 16) -cne '89504E470D0A1A0A0000000D49484452')
    {
        throw "Invalid PNG header: $File"
    }
    $width = [long]$header[16] * 16777216 + [long]$header[17] * 65536 + $header[18] * 256 + $header[19]
    $height = [long]$header[20] * 16777216 + [long]$header[21] * 65536 + $header[22] * 256 + $header[23]
    if ($width -lt 1 -or $height -lt 1 -or $width -gt 16384 -or $height -gt 16384)
    {
        throw "PNG dimensions are outside the DX12 Texture2D limits: $File"
    }
    return @{ Width = $width; Height = $height }
}

# Project の Cache 外へ向く Junction、Symbolic Link、その他の再解析点を開かない
function Test-CueTextureCachePath([string]$CacheFile)
{
    $directory = [IO.DirectoryInfo]::new([IO.Path]::GetDirectoryName($CacheFile))
    $directoryAttributes = $directory.Attributes
    if ([int]$directoryAttributes -ne -1 -and $directoryAttributes.HasFlag([IO.FileAttributes]::ReparsePoint))
    {
        return $false
    }
    $entry = [IO.FileInfo]::new($CacheFile)
    $fileAttributes = $entry.Attributes
    return [int]$fileAttributes -eq -1 -or -not $fileAttributes.HasFlag([IO.FileAttributes]::ReparsePoint)
}

# Key と Payload Hash を同じ File に置き、同時に Cook する場合も一組として読み込む
function Restore-CueTextureCook([string]$CacheFile, [string]$Key, [string]$Output)
{
    $header = [byte[]]::new($textureCacheHeaderSize)
    try
    {
        if (-not (Test-CueTextureCachePath $CacheFile) -or -not [IO.File]::Exists($CacheFile)) { return $false }
        $share = [IO.FileShare]::Read -bor [IO.FileShare]::Delete
        $cached = [IO.File]::Open($CacheFile, [IO.FileMode]::Open, [IO.FileAccess]::Read, $share)
        try
        {
            $length = $cached.Length - $textureCacheHeaderSize
            if ($length -le 148 -or $length -gt $maxDdsSize) { return $false }
            $cached.ReadExactly($header, 0, $header.Length)
            if ([Convert]::ToHexString($header, 0, 32) -cne $Key) { return $false }
            $restored = [IO.File]::Open($Output, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write)
            try { $cached.CopyTo($restored) }
            finally { $restored.Dispose() }
        }
        finally { $cached.Dispose() }
        $expected = [Convert]::ToHexString($header, 32, 32)
        if ((Get-FileHash -LiteralPath $Output -Algorithm SHA256).Hash -ceq $expected) { return $true }
    }
    catch [IO.IOException], [UnauthorizedAccessException] { }
    [IO.File]::Delete($Output)
    return $false
}

# 同じ Asset ID の直近の成果物だけを残し、生成中の File は他の Cook に公開しない
function Save-CueTextureCook([string]$CacheFile, [string]$Key, [string]$Payload)
{
    $directory = [IO.Path]::GetDirectoryName($CacheFile)
    $temporary = $null
    try
    {
        if (-not (Test-CueTextureCachePath $CacheFile)) { return }
        [IO.Directory]::CreateDirectory($directory) | Out-Null
        $temporary = Join-Path $directory ("texture-{0}.tmp" -f [Guid]::NewGuid().ToString('N'))
        $keyBytes = [Convert]::FromHexString($Key)
        $ddsHash = (Get-FileHash -LiteralPath $Payload -Algorithm SHA256).Hash
        $hashBytes = [Convert]::FromHexString($ddsHash)
        $stream = [IO.File]::Open($temporary, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write)
        try
        {
            $stream.Write($keyBytes, 0, $keyBytes.Length)
            $stream.Write($hashBytes, 0, $hashBytes.Length)
            $source = [IO.File]::OpenRead($Payload)
            try { $source.CopyTo($stream) }
            finally { $source.Dispose() }
            $stream.Flush($true)
        }
        finally { $stream.Dispose() }
        [IO.File]::Move($temporary, $CacheFile, $true)
    }
    catch [IO.IOException], [UnauthorizedAccessException] { }
    finally
    {
        if ($temporary -and [IO.File]::Exists($temporary)) { [IO.File]::Delete($temporary) }
    }
}

# Cook 対象の正本を読み、リンク先の Source を暗黙に取り込まない
function Read-CueAssetFields([IO.FileInfo]$File, [string[]]$Required, [string[]]$Optional = @())
{
    if ($File.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint) -or $File.Length -gt 4096)
    {
        throw "Invalid asset metadata file: $($File.FullName)"
    }
    $fields = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
    $bytes = [IO.File]::ReadAllBytes($File.FullName)
    $content = $utf8.GetString($bytes)
    if ($content.StartsWith([char]0xFEFF)) { $content = $content.Substring(1) }
    foreach ($raw in ($content -split '\r?\n'))
    {
        $line = $raw.Trim($whitespace)
        if ($line -ceq '') { continue }
        $separator = $line.IndexOf('=')
        if ($separator -lt 1) { throw "Invalid asset metadata line: $($File.FullName)" }
        $key = $line.Substring(0, $separator).Trim($whitespace)
        $value = $line.Substring($separator + 1).Trim($whitespace)
        if (($key -cnotin $Required -and $key -cnotin $Optional) -or [string]::IsNullOrEmpty($value) -or
            -not $fields.TryAdd($key, $value))
        {
            throw "Unknown, empty or repeated asset field '$key': $($File.FullName)"
        }
    }
    foreach ($key in $Required)
    {
        if (-not $fields.ContainsKey($key)) { throw "Missing asset field '$key': $($File.FullName)" }
    }
    if ($fields['version'] -cne '1' -or $fields['assetId'] -cnotmatch $idPattern -or
        $fields['assetId'] -ceq '00000000-0000-0000-0000-000000000000')
    {
        throw "Unsupported asset version or invalid Asset ID: $($File.FullName)"
    }
    return ,$fields
}

# 変換済み Model を再解析せず、Header から ID と Payload の境界だけを検証する
function Read-CueModel([IO.FileInfo]$File)
{
    if ($File.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint) -or $File.Length -lt 96 -or
        $File.Length -gt (64 * 1024 * 1024))
    {
        throw "Invalid cooked Model file: $($File.FullName)"
    }
    $reader = [IO.BinaryReader]::new($File.OpenRead())
    try
    {
        $magic = [Text.Encoding]::ASCII.GetString($reader.ReadBytes(8))
        $id = [Text.Encoding]::ASCII.GetString($reader.ReadBytes(36))
        $materialId = [Text.Encoding]::ASCII.GetString($reader.ReadBytes(36))
        if ($materialId -ceq [string]::new([char]0, 36)) { $materialId = $null }
        $vertices = $reader.ReadUInt32()
        $indices = $reader.ReadUInt32()
        $attributes = $reader.ReadUInt32()
        $indexWidth = $reader.ReadUInt32()
        $vertexWidth = 12
        if ($attributes -band 1) { $vertexWidth += 12 }
        if ($attributes -band 2) { $vertexWidth += 8 }
        [long]$size = 96L + [long]$vertices * $vertexWidth + [long]$indices * $indexWidth
        if ($magic -cne 'CUEMODL1' -or $id -cnotmatch $idPattern -or
            $id -ceq '00000000-0000-0000-0000-000000000000' -or
            ($materialId -and ($materialId -cnotmatch $idPattern -or $materialId -ceq $id -or
                $materialId -ceq '00000000-0000-0000-0000-000000000000')) -or
            $vertices -eq 0 -or $indices -eq 0 -or $indices % 3 -ne 0 -or $attributes -gt 3 -or
            $indexWidth -notin @(2, 4) -or $size -ne $reader.BaseStream.Length)
        {
            throw "Invalid cooked Model header: $($File.FullName)"
        }
        $reader.BaseStream.Position = 0
        return @{
            Kind = [uint32]3; AssetId = $id; MaterialId = $materialId; Cooked = $File; Size = [uint64]$size
            Header = [Convert]::ToHexString($reader.ReadBytes(96))
        }
    }
    finally { $reader.Dispose() }
}

# Tool を利用する Windows x64 Build でだけ、公式 Release と固定 Hash を検証して取得する
function Get-CueTexconv()
{
    $directory = Join-Path $ToolCache "DirectXTex/$texconvVersion"
    [IO.Directory]::CreateDirectory($directory) | Out-Null
    $tool = Join-Path $directory 'texconv.exe'
    if (-not [IO.File]::Exists($tool))
    {
        $download = Join-Path $directory ("texconv-{0}.download" -f [Guid]::NewGuid().ToString('N'))
        try
        {
            Invoke-WebRequest -Uri $texconvUrl -OutFile $download -TimeoutSec 90
            if ((Get-FileHash -LiteralPath $download -Algorithm SHA256).Hash -ine $texconvSha256)
            {
                throw 'DirectXTex texconv download SHA-256 mismatch'
            }
            try { [IO.File]::Move($download, $tool, $false) }
            catch [IO.IOException] { if (-not [IO.File]::Exists($tool)) { throw } }
        }
        finally { [IO.File]::Delete($download) }
    }
    if ((Get-FileHash -LiteralPath $tool -Algorithm SHA256).Hash -ine $texconvSha256)
    {
        throw 'DirectXTex texconv cache SHA-256 mismatch'
    }
    return $tool
}

# 依存・型を検証した本文をそのまま Pack へ書くため、書込みを禁止して一度だけ読む
function Read-CueBoundedFile([IO.FileInfo]$File, [int]$MinimumSize, [int]$MaximumSize, [string]$Label)
{
    if (-not $File.Exists -or $File.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint))
    {
        throw "$Label is missing or is a reparse point: $($File.FullName)"
    }
    $stream = [IO.File]::OpenRead($File.FullName)
    try
    {
        if ($stream.Length -lt $MinimumSize -or $stream.Length -gt $MaximumSize)
        {
            throw "$Label size is invalid: $($File.FullName)"
        }
        $bytes = [byte[]]::new([int]$stream.Length)
        $stream.ReadExactly($bytes, 0, $bytes.Length)
        return ,$bytes
    }
    finally { $stream.Dispose() }
}

# Editor と同じ C++ 検証を現在の CSV に適用し、成功した Payload だけを Pack の入力にする
function Add-CueCookedTables(
    [Collections.Generic.SortedDictionary[string,object]]$Assets,
    [string]$Cooker, [string]$Content, [string]$OutputDirectory)
{
    if (-not $Cooker -or -not [IO.Path]::IsPathFullyQualified($Cooker) -or -not [IO.File]::Exists($Cooker))
    {
        throw 'CueDataTableCooker is required to cook registered data tables'
    }
    $directory = Join-Path $OutputDirectory ('.tables-' + [Guid]::NewGuid().ToString('N'))
    [IO.Directory]::CreateDirectory($directory) | Out-Null
    try
    {
        $result = & $Cooker cook-tables --content ([IO.Path]::GetFullPath($Content)) --output $directory
        if ($LASTEXITCODE -ne 0)
        {
            throw "Data table cook failed: $($result -join "`n")"
        }
        $manifest = ConvertFrom-Json -InputObject ($result -join "`n") -AsHashtable -NoEnumerate -Depth 4
        if ($manifest -isnot [Collections.IDictionary] -or $manifest.schemaVersion -ne 1 -or
            $manifest.success -cne $true -or $manifest.tables -isnot [Array] -or
            $manifest.tables.Count -eq 0 -or $Assets.Count + $manifest.tables.Count -gt 65536)
        {
            throw 'Invalid cooked data table manifest'
        }
        $budget = $maxTotalDataTableSize
        foreach ($id in $manifest.tables)
        {
            if ($id -isnot [string] -or $id -cnotmatch $idPattern -or $id -ceq $nilId -or $Assets.ContainsKey($id))
            {
                throw "Invalid or duplicate data table Asset ID: $id"
            }
            $file = [IO.FileInfo]::new((Join-Path $directory "$id.tablebin"))
            $remaining = [Math]::Min($maxDataTableSize, $budget)
            $bytes = Read-CueBoundedFile $file 1 $remaining "Data table $id"
            $budget -= $bytes.Length
            $Assets.Add($id, @{ Kind = [uint32]7; Table = $bytes; Size = [uint64]$bytes.Length })
        }
    }
    finally
    {
        # 一意な直下に配置した Payload だけを対象にし、外部の Directory は削除しない
        if (-not [IO.File]::GetAttributes($directory).HasFlag([IO.FileAttributes]::ReparsePoint))
        {
            foreach ($file in [IO.Directory]::EnumerateFiles($directory, '*.tablebin'))
            {
                [IO.File]::Delete($file)
            }
            [IO.Directory]::Delete($directory, $false)
        }
    }
}

# Prefab の識別子、親子関係、直接依存を検証したうえで、元の UTF-8 本文を保持する
function Read-CuePrefab([IO.FileInfo]$File)
{
    $bytes = Read-CueBoundedFile $File 1 $maxSceneSize 'Prefab'
    try { $content = $utf8.GetString($bytes) }
    catch [Text.DecoderFallbackException] { throw "Invalid Prefab UTF-8: $($File.FullName)" }
    if ($content.StartsWith([char]0xfeff)) { $content = $content.Substring(1) }
    if ($content.Contains([char]0)) { throw "Invalid Prefab NUL character: $($File.FullName)" }

    $header = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
    $parents = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
    $objectFields = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $references = [Collections.Generic.SortedDictionary[string,uint32]]::new([StringComparer]::Ordinal)
    $scriptAssets = [Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal)
    $objectId = ''
    foreach ($sourceLine in $content.Split("`n"))
    {
        $line = $sourceLine.Trim($whitespace)
        if (-not $line -or $line.StartsWith('#')) { continue }
        if ($line.StartsWith('['))
        {
            if (-not $line.StartsWith('[object ', [StringComparison]::Ordinal) -or -not $line.EndsWith(']'))
            {
                throw "Invalid Prefab object section: $($File.FullName)"
            }
            if ($objectId -and -not $objectFields.Contains('name'))
            {
                throw "Missing Prefab object name for $objectId in $($File.FullName)"
            }
            $objectId = $line.Substring(8, $line.Length - 9).Trim($whitespace)
            if ($objectId -cnotmatch $idPattern -or $objectId -ceq $nilId -or -not $parents.TryAdd($objectId, ''))
            {
                throw "Invalid or duplicate Prefab object ID '$objectId': $($File.FullName)"
            }
            if ($parents.Count -gt 4096) { throw "Too many Prefab objects: $($File.FullName)" }
            $objectFields.Clear()
            continue
        }

        $separator = $line.IndexOf('=')
        if ($separator -lt 1) { throw "Invalid Prefab field: $($File.FullName)" }
        $key = $line.Substring(0, $separator).Trim($whitespace)
        $value = $line.Substring($separator + 1).Trim($whitespace)
        if (-not $key -or -not $value) { throw "Empty Prefab field '$key': $($File.FullName)" }
        if ($key -ceq 'name' -and ($utf8.GetByteCount($value) -gt 256 -or $value -match '[\x00-\x1f\x7f]'))
        {
            throw "Invalid Prefab name: $($File.FullName)"
        }
        if (-not $objectId)
        {
            if ($key -cnotin @('prefabVersion', 'prefabId', 'name') -or -not $header.TryAdd($key, $value))
            {
                throw "Unknown or duplicate Prefab header field '$key': $($File.FullName)"
            }
            continue
        }

        if (-not $objectFields.Add($key)) { throw "Duplicate Prefab object field '$key': $($File.FullName)" }
        if ($key.StartsWith('script.', [StringComparison]::Ordinal))
        {
            if ($header['prefabVersion'] -cne '2')
            {
                throw "Prefab Script Component requires prefabVersion=2: $($File.FullName)"
            }
            if ($value.StartsWith('asset:', [StringComparison]::Ordinal))
            {
                $reference = $value.Substring(6)
                if ($reference) { [void]$scriptAssets.Add($reference) }
            }
            continue
        }
        if ($key -ceq 'parent')
        {
            if ($value -cnotmatch $idPattern -or $value -ceq $nilId)
            {
                throw "Invalid Prefab parent ID '$value': $($File.FullName)"
            }
            $parents[$objectId] = $value
            continue
        }
        if ($key -cnotin @('mesh.assetId', 'material.assetId'))
        {
            # Prefab の既知キーだけを通す。Component の値は実体化と共通の C++ Parser が検証する
            if ($key -cnotin @('name', 'active', 'transform.position', 'transform.rotation', 'transform.scale',
                              'camera.projection', 'camera.fovYRadians', 'camera.near', 'camera.far'))
            {
                throw "Unknown Prefab object field '$key': $($File.FullName)"
            }
            continue
        }
        if ($key -ceq 'mesh.assetId' -and $value -ceq 'cue://engine/mesh/cube') { continue }
        if ($value -cnotmatch $idPattern -or $value -ceq $nilId)
        {
            throw "Invalid Prefab asset ID '$value' for '$key': $($File.FullName)"
        }
        [uint32]$kind = if ($key -ceq 'mesh.assetId') { 3 } else { 2 }
        if ($references.ContainsKey($value) -and $references[$value] -ne $kind)
        {
            throw "Prefab refers to Asset ID '$value' with different types: $($File.FullName)"
        }
        $references[$value] = $kind
    }

    if ($header['prefabVersion'] -cnotin @('1', '2') -or $header['prefabId'] -cnotmatch $idPattern -or
        $header['prefabId'] -ceq $nilId -or -not $header.ContainsKey('name'))
    {
        throw "Invalid Prefab version, ID or name: $($File.FullName)"
    }
    if (-not $objectId -or -not $objectFields.Contains('name'))
    {
        throw "Missing Prefab object or object name: $($File.FullName)"
    }

    # 前方参照を許可し、各親チェーンを一度だけたどって欠損参照と循環を検出する
    $validated = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $ancestry = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($id in $parents.Keys)
    {
        $ancestry.Clear()
        $current = $id
        while ($current -and -not $validated.Contains($current))
        {
            if (-not $parents.ContainsKey($current) -or -not $ancestry.Add($current))
            {
                throw "Missing or cyclic Prefab parent '$current' for $id in $($File.FullName)"
            }
            $current = $parents[$current]
        }
        $validated.UnionWith($ancestry)
    }

    return @{
        AssetId = $header['prefabId']
        Kind = [uint32]6
        Prefab = $bytes
        Size = [uint64]$bytes.Length
        Source = $File
        TypedReferences = $references
        References = $references.Keys
        ScriptAssets = $scriptAssets
    }
}

# Scene 本文と、描画開始時に必要な直接依存を同じ世代から取り出す
function Read-CueScene([IO.FileInfo]$File, [bool]$RequiresIdentity)
{
    $bytes = Read-CueBoundedFile $File 1 $maxSceneSize 'Scene'
    $content = $utf8.GetString($bytes)
    if ($content.StartsWith([char]0xfeff)) { $content = $content.Substring(1) }
    if ($content.Contains([char]0)) { throw "Invalid Scene text: $($File.FullName)" }
    $id = $null
    $version = $null
    $isObject = $false
    $references = [Collections.Generic.SortedDictionary[string,uint32]]::new([StringComparer]::Ordinal)
    $scriptAssets = [Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal)
    foreach ($sourceLine in $content.Split("`n"))
    {
        $line = $sourceLine.Trim($whitespace)
        if (-not $line -or $line.StartsWith('#')) { continue }
        if ($line.StartsWith('['))
        {
            $isObject = $true
            continue
        }
        $separator = $line.IndexOf('=')
        if ($separator -lt 1) { continue }
        $key = $line.Substring(0, $separator).Trim($whitespace)
        $value = $line.Substring($separator + 1).Trim($whitespace)
        if ($RequiresIdentity -and -not $isObject)
        {
            if ($key -ceq 'sceneId')
            {
                if ($null -ne $id) { throw "Duplicate Scene ID: $($File.FullName)" }
                $id = $value
            }
            elseif ($key -ceq 'formatVersion')
            {
                if ($null -ne $version) { throw "Duplicate Scene format version: $($File.FullName)" }
                $version = $value
            }
            continue
        }
        if ($RequiresIdentity -and $key.StartsWith('script.', [StringComparison]::Ordinal) -and
            $value.StartsWith('asset:', [StringComparison]::Ordinal))
        {
            $reference = $value.Substring(6)
            if ($reference) { [void]$scriptAssets.Add($reference) }
        }
        $kind = if ($key -ceq 'material.assetId') { 2 }
                elseif ($key -ceq 'mesh.assetId' -and $value -cne 'cue://engine/mesh/cube') { 3 }
                else { 0 }
        if ($kind)
        {
            [uint32]$existing = 0
            if ($references.TryGetValue($value, [ref]$existing) -and $existing -ne $kind)
            {
                throw "Scene dependency has conflicting types: $($File.FullName) -> $value"
            }
            $references[$value] = $kind
        }
    }
    if ($RequiresIdentity -and ($id -cnotmatch $idPattern -or $id -ceq $nilId -or
                                $version -cnotin @('1', '2', '3', '4', '5')))
    {
        throw "Scene ID or format version is invalid: $($File.FullName)"
    }
    return @{
        AssetId = $id
        Kind = [uint32]4
        Scene = $bytes
        Size = [uint64]$bytes.Length
        Source = $File
        TypedReferences = $references
        References = $references.Keys
        ScriptAssets = $scriptAssets
    }
}

# Cook を始める前に ID と型を確定し、製品内の参照先が揃うことを確認する
$assets = [Collections.Generic.SortedDictionary[string,object]]::new([StringComparer]::Ordinal)
$startupFile = [IO.FileInfo]::new($StartupScene)
$startup = Read-CueScene $startupFile ([bool]$PackStartupScene)
$hasDataTables = $false
$directories = [Collections.Generic.Stack[IO.DirectoryInfo]]::new()
$directories.Push([IO.DirectoryInfo]::new($ContentRoot))
while ($directories.Count -ne 0)
{
    foreach ($entry in $directories.Pop().EnumerateFileSystemInfos())
    {
        if ($entry -is [IO.DirectoryInfo])
        {
            if (-not $entry.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint)) { $directories.Push($entry) }
            continue
        }
        if ($entry.Extension -ieq '.cuemeta')
        {
            $fields = Read-CueAssetFields $entry @('version', 'assetId', 'type', 'colorSpace') @('includeInPackage')
            $source = [IO.FileInfo]::new($entry.FullName.Substring(0, $entry.FullName.Length - '.cuemeta'.Length))
            if ($fields['type'] -cne 'Texture' -or $fields['colorSpace'] -cnotin @('sRGB', 'Linear') -or
                $source.Extension -ine '.png' -or -not $source.Exists -or
                $source.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint))
            {
                throw "Texture source or color space is invalid: $($entry.FullName)"
            }
            $includeInPackage = $null
            if ($fields.TryGetValue('includeInPackage', [ref]$includeInPackage) -and
                $includeInPackage -cnotin @('true', 'false'))
            {
                throw "Texture includeInPackage must be true or false: $($entry.FullName)"
            }
            $asset = @{
                Kind = [uint32]1
                Source = $source
                ColorSpace = $fields['colorSpace']
                IncludeInPackage = $includeInPackage -ceq 'true'
            }
            $id = $fields['assetId']
        }
        elseif ($entry.Extension -ieq '.cuemat')
        {
            $fields = Read-CueAssetFields $entry @('version', 'assetId', 'type', 'baseColor') @('baseColorTexture')
            $components = $fields['baseColor'].Split(',')
            if ($fields['type'] -cne 'Material' -or $components.Length -ne 4)
            {
                throw "Material type or baseColor is invalid: $($entry.FullName)"
            }
            $canonical = foreach ($component in $components)
            {
                [float]$value = 0
                if ($component.Trim($whitespace).StartsWith('+') -or
                    -not [float]::TryParse($component, [Globalization.NumberStyles]::Float, $culture, [ref]$value) -or
                    -not [float]::IsFinite($value) -or $value -lt 0 -or $value -gt 1)
                {
                    throw "Material baseColor component is invalid: $($entry.FullName)"
                }
                $value.ToString('R', $culture)
            }
            $textureId = $null
            if ($fields.TryGetValue('baseColorTexture', [ref]$textureId) -and $textureId -cnotmatch $idPattern)
            {
                throw "Material texture ID is invalid: $($entry.FullName)"
            }
            $text = "version=1`nassetId=$($fields['assetId'])`ntype=Material`nbaseColor=$($canonical -join ',')`n"
            if ($textureId) { $text += "baseColorTexture=$textureId`n" }
            $asset = @{ Kind = [uint32]2; Material = $utf8.GetBytes($text); TextureId = $textureId }
            $id = $fields['assetId']
        }
        elseif ($entry.Extension -ieq '.cuemodel')
        {
            $asset = Read-CueModel $entry
            $id = $asset.AssetId
        }
        elseif ($entry.Extension -ieq '.cuetable')
        {
            $hasDataTables = $true
            continue
        }
        elseif ($PackStartupScene -and $entry.Extension -ieq '.cueprefab')
        {
            $asset = Read-CuePrefab $entry
            $id = $asset.AssetId
        }
        elseif ($PackStartupScene -and $entry.Extension -ieq '.cuescene')
        {
            if ($entry.FullName.Equals($startupFile.FullName, [StringComparison]::OrdinalIgnoreCase)) { continue }
            $asset = Read-CueScene $entry $true
            $id = $asset.AssetId
        }
        else { continue }
        if ($assets.ContainsKey($id)) { throw "Duplicate Asset ID: $id ($($entry.FullName))" }
        $assets.Add($id, $asset)
        if ($assets.Count -gt 65536) { throw 'Too many assets for a single Cue asset pack' }
    }
}
if ($PackStartupScene)
{
    if ($assets.ContainsKey($startup.AssetId)) { throw "Duplicate Asset ID for Startup Scene: $($startup.AssetId)" }
    $assets.Add($startup.AssetId, $startup)
}
$outputDirectory = [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($OutputFile))
if ($hasDataTables)
{
    if (-not $PackStartupScene)
    {
        throw 'Registered data tables require -PackStartupScene'
    }
    Add-CueCookedTables $assets $DataTableCooker $ContentRoot $outputDirectory
}
# 実行時読込み向けの明示指定を収録対象に加える。起動 Scene の依存情報には含めない
$selected = [Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal)
foreach ($entry in $assets.GetEnumerator())
{
    if ($entry.Value.Kind -eq 7 -or ($entry.Value.Kind -eq 1 -and $entry.Value.IncludeInPackage))
    {
        [void]$selected.Add($entry.Key)
    }
}
# Scene と Prefab の依存をすべて収録し、各 Scene の索引には自身の直接参照だけを保存する
$referencedMaterials = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
$definitions = if ($PackStartupScene) { $assets.Values | Where-Object Kind -in @(4, 6) } else { $startup }
foreach ($definition in $definitions)
{
    if ($PackStartupScene) { [void]$selected.Add($definition.AssetId) }
    $source = $definition.Source.FullName
    foreach ($reference in $definition.TypedReferences.GetEnumerator())
    {
        $id = $reference.Key
        if (-not $assets.ContainsKey($id) -or $assets[$id].Kind -ne $reference.Value)
        {
            $type = if ($reference.Value -eq 3) { 'Model' } else { 'Material' }
            throw "$type is missing or has the wrong type: $source -> $id"
        }
        [void]$selected.Add($id)
        $materialId = if ($reference.Value -eq 2) { $id } else { $assets[$id].MaterialId }
        if ($materialId) { [void]$referencedMaterials.TryAdd($materialId, $source) }
    }
    # Script の参照先は必要になった時点で取得できるよう収録し、Scene の直接依存へは加えない
    foreach ($id in $definition.ScriptAssets)
    {
        if (-not $assets.ContainsKey($id) -or $assets[$id].Kind -notin @(1, 2, 3, 7))
        {
            throw "Script Asset is missing or has the wrong type: $source -> $id"
        }
        [void]$selected.Add($id)
        $materialId = if ($assets[$id].Kind -eq 2) { $id } else { $assets[$id].MaterialId }
        if ($materialId) { [void]$referencedMaterials.TryAdd($materialId, $source) }
    }
}

foreach ($reference in $referencedMaterials.GetEnumerator())
{
    $materialId = $reference.Key
    if (-not $assets.ContainsKey($materialId) -or $assets[$materialId].Kind -ne 2)
    {
        throw "$($reference.Value) Material is missing or has the wrong type: $materialId"
    }
    [void]$selected.Add($materialId)
    $textureId = $assets[$materialId].TextureId
    if ($textureId)
    {
        if (-not $assets.ContainsKey($textureId) -or $assets[$textureId].Kind -ne 1)
        {
            throw "Material texture is missing or has the wrong type: $textureId (referenced by $materialId)"
        }
        [void]$selected.Add($textureId)
    }
}
$packMagic = 'CUEPACK2'
if ($PackStartupScene)
{
    if ($selected.Count -gt 65536) { throw 'Too many assets for a single Cue asset pack' }
    $packMagic = 'CUEPACK3'
}

if ($ShaderManifest)
{
    # Cooker が確定した ID・Key・DXIL だけを受け取り、他の Asset と同じ索引に追加する
    $manifestBytes = Read-CueBoundedFile ([IO.FileInfo]::new($ShaderManifest)) 1 (1024 * 1024) 'Shader manifest'
    $shaderRecords = ConvertFrom-Json -InputObject $utf8.GetString($manifestBytes) -AsHashtable -NoEnumerate -Depth 8
    if ($shaderRecords -isnot [Array] -or $shaderRecords.Count -eq 0)
    {
        throw "Shader manifest must contain a non-empty array: $ShaderManifest"
    }
    if ($selected.Count + $shaderRecords.Count -gt 65536) { throw 'Too many assets for a single Cue asset pack' }

    $shaderKeys = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $shaderBudget = $maxTotalShaderSize
    foreach ($record in $shaderRecords)
    {
        if ($record -isnot [Collections.IDictionary] -or $record.Count -ne 3 -or
            $record.id -isnot [string] -or $record.id -cnotmatch $idPattern -or
            $record.id -ceq '00000000-0000-0000-0000-000000000000' -or
            $record.key -isnot [string] -or $record.key -cnotmatch '^[^|]+\|[^|]+\|[^|]+\|' -or
            $record.key -match '[\x00-\x1F\x7F]' -or
            $record.path -isnot [string] -or -not [IO.Path]::IsPathFullyQualified($record.path))
        {
            throw "Invalid Shader manifest record: $ShaderManifest"
        }
        if ($assets.ContainsKey($record.id)) { throw "Duplicate Asset ID for Shader: $($record.id)" }
        if (-not $shaderKeys.Add($record.key)) { throw "Duplicate Shader key: $($record.key)" }
        $keyBytes = $utf8.GetBytes($record.key)
        if ($keyBytes.Length -gt $maxShaderKeySize) { throw "Shader key is too long: $($record.id)" }

        $headerSize = 4 + $keyBytes.Length
        $remaining = [Math]::Min($maxShaderBytecodeSize, $shaderBudget - $headerSize)
        $bytecode = Read-CueBoundedFile ([IO.FileInfo]::new($record.path)) 32 $remaining "Shader $($record.key)"
        if ([Text.Encoding]::ASCII.GetString($bytecode, 0, 4) -cne 'DXBC' -or
            [BitConverter]::ToUInt32($bytecode, 24) -ne $bytecode.Length)
        {
            throw "Invalid DXIL container: $($record.key)"
        }
        $size = $headerSize + $bytecode.Length
        $shaderBudget -= $size
        $assets.Add($record.id, @{
            Kind = [uint32]5
            ShaderKey = $keyBytes
            Shader = $bytecode
            Size = [uint64]$size
        })
        [void]$selected.Add($record.id)
    }
    $packMagic = 'CUEPACK4'
}
if ($hasDataTables)
{
    $packMagic = 'CUEPACK5'
}

# 一意な途中生成 File だけを使い、完成した Pack を原子的に公開する
[IO.Directory]::CreateDirectory($outputDirectory) | Out-Null
$nonce = [Guid]::NewGuid().ToString('N')
$temporaryPack = Join-Path $outputDirectory ".assets-$nonce.tmp"
$workDirectory = Join-Path $outputDirectory ".assets-$nonce"
$temporaryTextures = [Collections.Generic.List[string]]::new()
try
{
    $textureTool = $null
    foreach ($id in $selected)
    {
        $asset = $assets[$id]
        if ($asset.Kind -eq 2)
        {
            $asset.Size = [uint64]$asset.Material.Length
            continue
        }
        if ($asset.Kind -ne 1) { continue }
        [IO.Directory]::CreateDirectory($workDirectory) | Out-Null
        # 素材名の衝突と WIC の入力規則を避けるため、作業 File の名前は永続 ID で固定する
        $inputFile = Join-Path $workDirectory "$id.png"
        $outputTexture = Join-Path $workDirectory "$id.dds"
        $temporaryTextures.Add($inputFile)
        $temporaryTextures.Add($outputTexture)
        [IO.File]::Copy($asset.Source.FullName, $inputFile, $false)
        $extent = Get-CuePngExtent $inputFile
        # 最上位 Mip が 4x4 Block 境界に揃わない画像は、寸法を保ったまま RGBA8 とする
        $format = 'R8G8B8A8_UNORM'
        if ($extent.Width % 4 -eq 0 -and $extent.Height % 4 -eq 0)
        {
            $format = 'BC7_UNORM'
        }
        $gamma = '--ignore-srgb'
        if ($asset.ColorSpace -ceq 'sRGB')
        {
            $format += '_SRGB'
            $gamma = '-srgb'
        }
        # 出力を左右する入力・対象・Tool・設定が揃って一致した場合だけ、既存 DDS を再利用する
        $pngHash = (Get-FileHash -LiteralPath $inputFile -Algorithm SHA256).Hash
        $options = @('-nologo', '-ft', 'DDS', '-dx10', '-m', '0', '-nogpu', '-f', $format, $gamma)
        $keySource = "CueTextureCook1|${TargetPlatform}|${TargetArchitecture}|${texconvSha256}|${pngHash}|$($options -join ' ')"
        $key = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($utf8.GetBytes($keySource)))
        $cacheFile = Join-Path $ToolCache "TextureCook/$id.dds.cache"
        $restored = Restore-CueTextureCook $cacheFile $key $outputTexture
        if (-not $restored)
        {
            if (-not $textureTool) { $textureTool = Get-CueTexconv }
            # 末尾 1x1 まで生成し、Cook 実行機の GPU を使わず同じ出力が得られるようにする
            $process = & $textureTool @options -o $workDirectory -- $inputFile
            if ($LASTEXITCODE -ne 0 -or -not [IO.File]::Exists($outputTexture))
            {
                throw "Texture cook failed: $($asset.Source.FullName)`n$($process -join "`n")"
            }
        }
        $asset.Cooked = [IO.FileInfo]::new($outputTexture)
        $asset.Size = [uint64]$asset.Cooked.Length
        if ($asset.Size -le 148 -or $asset.Size -gt $maxDdsSize)
        {
            throw "Cooked DDS has an invalid size: $($asset.Source.FullName)"
        }
        if (-not $restored) { Save-CueTextureCook $cacheFile $key $outputTexture }
    }

    # 永続 ID 順の行番号を使って、本文の参照と同じ依存先を索引へ登録する
    $rows = [Collections.Generic.Dictionary[string,uint32]]::new([StringComparer]::Ordinal)
    $dependencies = [Collections.Generic.List[uint32]]::new()
    foreach ($id in $selected)
    {
        $rows.Add($id, [uint32]$rows.Count)
    }
    foreach ($id in $selected)
    {
        $asset = $assets[$id]
        $asset.DependencyStart = [uint32]$dependencies.Count
        $references = if ($asset.Kind -in @(4, 6)) { $asset.References } else { $asset.MaterialId ?? $asset.TextureId }
        foreach ($reference in $references)
        {
            if (-not $reference) { continue }
            [uint32]$target = 0
            if (-not $rows.TryGetValue($reference, [ref]$target))
            {
                throw "Pack dependency is missing: $id -> $reference"
            }
            $dependencies.Add($target)
        }
        $asset.DependencyCount = [uint32]($dependencies.Count - $asset.DependencyStart)
        if ($PackStartupScene -and $dependencies.Count -gt $maxIndexedDependencies)
        {
            throw 'Too many dependencies for a single Cue asset pack'
        }
    }

    $stream = [IO.FileStream]::new($temporaryPack, [IO.FileMode]::CreateNew)
    try
    {
        $writer = [IO.BinaryWriter]::new($stream, $utf8, $true)
        try
        {
            # AssetPack.cpp と共通の契約。固定長の索引、依存先の行番号、Payload の順に書く
            $writer.Write([Text.Encoding]::ASCII.GetBytes($packMagic))
            $writer.Write([uint32]$selected.Count)
            $writer.Write([uint32]$dependencies.Count)
            [uint64]$offset = 16 + 72L * $selected.Count + 4L * $dependencies.Count
            foreach ($id in $selected)
            {
                $asset = $assets[$id]
                $writer.Write([Text.Encoding]::ASCII.GetBytes($id))
                $writer.Write($asset.Kind)
                $writer.Write($offset)
                $writer.Write($asset.Size)
                $writer.Write([uint32]1)
                $writer.Write($asset.DependencyStart)
                $writer.Write($asset.DependencyCount)
                $writer.Write([uint32]0)
                $offset += $asset.Size
            }
            foreach ($dependency in $dependencies)
            {
                $writer.Write($dependency)
            }
            foreach ($id in $selected)
            {
                $asset = $assets[$id]
                if ($asset.Kind -eq 2) { $writer.Write($asset.Material); continue }
                if ($asset.Kind -eq 4) { $writer.Write($asset.Scene); continue }
                if ($asset.Kind -eq 6) { $writer.Write($asset.Prefab); continue }
                if ($asset.Kind -eq 7) { $writer.Write($asset.Table); continue }
                if ($asset.Kind -eq 5)
                {
                    $writer.Write([uint32]$asset.ShaderKey.Length)
                    $writer.Write($asset.ShaderKey)
                    $writer.Write($asset.Shader)
                    continue
                }
                $inputStream = $asset.Cooked.OpenRead()
                try
                {
                    if ($inputStream.Length -ne $asset.Size) { throw "Cooked Payload changed: $($asset.Cooked.FullName)" }
                    if ($asset.Kind -eq 3)
                    {
                        # Resolve した ID と Material の参照が変われば旧 Pack の公開を保つ
                        $modelReader = [IO.BinaryReader]::new($inputStream, $utf8, $true)
                        try { $modelHeader = $modelReader.ReadBytes(96) }
                        finally { $modelReader.Dispose() }
                        if ([Convert]::ToHexString($modelHeader) -cne $asset.Header)
                        {
                            throw "Cooked Model changed: $($asset.Cooked.FullName)"
                        }
                        $writer.Write($modelHeader)
                    }
                    $inputStream.CopyTo($stream)
                }
                finally { $inputStream.Dispose() }
            }
            $writer.Flush()
        }
        finally { $writer.Dispose() }
        $stream.Flush($true)
    }
    finally { $stream.Dispose() }
    if (-not [IO.File]::Exists($OutputFile) -or
        (Get-FileHash -LiteralPath $temporaryPack -Algorithm SHA256).Hash -cne
        (Get-FileHash -LiteralPath $OutputFile -Algorithm SHA256).Hash)
    {
        [IO.File]::Move($temporaryPack, $OutputFile, $true)
    }
}
finally
{
    foreach ($file in $temporaryTextures) { [IO.File]::Delete($file) }
    if ([IO.Directory]::Exists($workDirectory)) { [IO.Directory]::Delete($workDirectory, $false) }
    [IO.File]::Delete($temporaryPack)
}
if ($PackStartupScene) { [Console]::WriteLine($startup.AssetId) }

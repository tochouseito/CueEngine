param(
    [Parameter(Mandatory)][string]$ContentRoot,
    [Parameter(Mandatory)][string]$OutputFile,
    [Parameter(Mandatory)][string]$StartupScene,
    [Parameter(Mandatory)][string]$ToolCache,
    [string]$PreviousPack,
    [string]$TargetPlatform = 'Windows',
    [string]$TargetArchitecture = 'x64',
    [switch]$PackStartupScene,
    [switch]$PlanOnly,
    [ValidateNotNullOrEmpty()][string]$DxcExecutable,
    [ValidateNotNullOrEmpty()][string]$ShaderManifest,
    [Alias('DataTableCooker', 'ProjectTool')][ValidateNotNullOrEmpty()][string]$AssetCooker)

$ErrorActionPreference = 'Stop'
$texconvVersion = 'may2026'
$texconvUrl = "https://github.com/microsoft/DirectXTex/releases/download/$texconvVersion/texconv.exe"
$texconvSha256 = 'dcfdec10244e02cf5037fba089c55fb7e1326b1c8181742d77d15fa5cb5eef06'
$utf8 = [Text.UTF8Encoding]::new($false, $true)
# Editor はパイプで診断を受け取るため、日本語の参照先も UTF-8 に揃える
if ($PlanOnly) { [Console]::OutputEncoding = $utf8 }
$culture = [Globalization.CultureInfo]::InvariantCulture
$idPattern = '^[a-f0-9]{8}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{12}$'
$nilId = '00000000-0000-0000-0000-000000000000'
$builtinIdPath = Join-Path $PSScriptRoot '../Engine/Source/Foundation/Public/Foundation/BuiltinAssetId.h'
$builtinMeshIds = @([regex]::Matches((Get-Content -LiteralPath $builtinIdPath -Raw),
        'k_\w+MeshId\s*=\s*"(?<id>cue://engine/mesh/\w+)"') | ForEach-Object { $_.Groups['id'].Value })
if (-not $builtinMeshIds) { throw 'Built-in mesh IDs are missing' }
$whitespace = [char[]]" `t`r"
$maxDdsSize = 148L + 256 * 1024 * 1024
# 制作時と同じ本文上限で Cook し、AssetPack が読めない Scene／Prefab を生成しない
$sceneFormatPath = Join-Path $PSScriptRoot '../Engine/Source/Assets/Public/Assets/SceneAssetFormat.h'
$sceneFormat = Get-Content -LiteralPath $sceneFormatPath -Raw
$sceneSize = [regex]::Match($sceneFormat, 'k_maxSceneAssetBytes\s*=\s*(?<mib>[0-9]+)\s*\*\s*1024\s*\*\s*1024\s*;')
$sceneCookHeader = [regex]::Match($sceneFormat, 'k_maxSceneCookHeaderBytes\s*=\s*(?<bytes>[0-9]+)\s*;')
if (-not $sceneSize.Success -or -not $sceneCookHeader.Success)
{
    throw 'Scene asset size limit is missing'
}
$maxSceneSize = [long]$sceneSize.Groups['mib'].Value * 1024 * 1024
$maxSceneCookHeaderSize = [long]$sceneCookHeader.Groups['bytes'].Value
$maxIndexedDependencies = 2 * 65536
# AssetPack.cpp の Shader 上限と同じにし、Pack を生成する前に容量を検証する
$maxShaderKeySize = 4096
$maxShaderBytecodeSize = 16 * 1024 * 1024
$maxTotalShaderSize = 64 * 1024 * 1024
$maxDataTableSize = 4 * 1024 * 1024
$maxTotalDataTableSize = 64 * 1024 * 1024
$maxAudioSize = 1024L * 1024 * 1024
$audioHeaderSize = 24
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
function Read-CueAssetFields([IO.FileInfo]$File, [string[]]$Required, [string[]]$Optional = @(),
                             [string]$VersionField = 'version')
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
    if ($fields[$VersionField] -cne '1' -or $fields['assetId'] -cnotmatch $idPattern -or
        $fields['assetId'] -ceq '00000000-0000-0000-0000-000000000000')
    {
        throw "Unsupported asset version or invalid Asset ID: $($File.FullName)"
    }
    return ,$fields
}

# Scene 本文を収録しない旧形式では依存収集時に単独の物理項目を検証する
function Assert-CuePhysicsField([IO.FileInfo]$File, [string]$Key, [string]$Value)
{
    $valid = switch -CaseSensitive ($Key)
    {
        'collider.shape' { $Value -cin @('box', 'sphere', 'capsule', 'mesh', 'box2d') }
        'rigidBody.motion' { $Value -cin @('static', 'kinematic', 'dynamic') }
        'collider.isTrigger' { $Value -cin @('true', 'false') }
        'rigidBody.useGravity' { $Value -cin @('true', 'false') }
        'collider.layer' { $Value -cmatch '^[0-9]+$' -and [uint32]$Value -le 31 }
        default
        {
            $values = $Value.Split(',')
            $components = if ($Key -cin @('collider.halfExtents', 'collider.offset')) { 3 } else { 1 }
            $ok = $values.Length -eq $components
            foreach ($component in $values)
            {
                [single]$number = 0
                if (![single]::TryParse($component, [Globalization.NumberStyles]::Float, $culture, [ref]$number) -or
                    ![single]::IsFinite($number) -or ($Key -cne 'collider.offset' -and $number -le 0))
                {
                    $ok = $false
                    break
                }
            }
            $ok
        }
    }
    if (!$valid) { throw "Invalid physics field $Key in $($File.FullName)" }
}

# 読込後の編集が検証結果と Pack に別々に反映されないよう、収録する本文そのものを渡す
function Read-CueValidation([IO.FileInfo]$File, [byte[]]$Bytes, [string]$Kind, [bool]$HasController,
                            [bool]$HasComponents, [Collections.Generic.List[object]]$TimelineAssets = $null)
{
    if (!$AssetCooker -or ![IO.Path]::IsPathFullyQualified($AssetCooker) -or ![IO.File]::Exists($AssetCooker))
    {
        throw "CueAssetCooker is required to validate components in $($File.FullName)"
    }
    $snapshot = [IO.Path]::GetTempFileName()
    try
    {
        [IO.File]::WriteAllBytes($snapshot, $Bytes)
        # 制御点の数値・補間方法は Scene / Prefab の共通 Parser で検証する
        $command = if ($HasController) { 'validate-controllers' }
                   elseif ($HasComponents) { 'validate-components' }
                   else { 'validate-colliders' }
        $result = & $AssetCooker $command $Kind $snapshot
        $status = $LASTEXITCODE
        $response = $result | ConvertFrom-Json
        if ($status -ne 0 -or $response.schemaVersion -ne 1 -or $response.success -ne $true)
        {
            if ($HasController) { throw "Invalid controller $($response.message) in $($File.FullName)" }
            if ($HasComponents) { throw "Invalid component $($response.message) in $($File.FullName)" }
            throw "Invalid physics field $($response.message) in $($File.FullName)"
        }
        if ($null -ne $TimelineAssets)
        {
            if ($null -eq $response.timelineAssets) { throw "Missing Timeline metadata in $($File.FullName)" }
            foreach ($item in $response.timelineAssets) { $TimelineAssets.Add($item) }
        }
        if ($HasController)
        {
            if (!$response.controllerClips) { throw "Missing Controller clip metadata in $($File.FullName)" }
            return $response.controllerClips
        }
    }
    finally
    {
        [IO.File]::Delete($snapshot)
    }
}

# 短尺動画は非圧縮映像と音声を別々に受け取る。フレーム数と PCM の長さを照合する
function Read-CueVideo([IO.FileInfo]$File)
{
    $keys = @('formatVersion', 'assetId', 'picture', 'audio', 'width', 'height', 'fps', 'frameCount', 'sampleRate', 'channels')
    $fields = Read-CueAssetFields $File $keys @() 'formatVersion'
    if ($fields['picture'] -notmatch '^[^./\\:][^/\\:]*\.bgr$' -or $fields['audio'] -notmatch '^[^./\\:][^/\\:]*\.pcm$')
    {
        throw "Invalid video source: $($File.FullName)"
    }
    $picture = [IO.FileInfo]::new((Join-Path $File.DirectoryName $fields['picture']))
    $audio = [IO.FileInfo]::new((Join-Path $File.DirectoryName $fields['audio']))
    [uint32]$width = $fields['width']
    [uint32]$height = $fields['height']
    [uint32]$fps = $fields['fps']
    [uint32]$frames = $fields['frameCount']
    [uint32]$rate = $fields['sampleRate']
    [uint32]$channels = $fields['channels']
    if (!$width -or $width -gt 8192 -or !$height -or $height -gt 8192 -or
        !$fps -or $fps -gt 240 -or !$frames -or $rate -lt 8000 -or $rate -gt 192000 -or
        $rate % $fps -ne 0 -or $channels -notin @(1, 2) -or !$picture.Exists -or !$audio.Exists -or
        $picture.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint) -or
        $audio.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint) -or
        $picture.Length + $audio.Length -gt 256MB -or $picture.Length -ne 3L * $width * $height * $frames -or
        $audio.Length -ne 2L * $channels * ($rate / $fps) * $frames)
    {
        throw "Invalid video format or duration: $($File.FullName)"
    }
    return @{
        AssetId = $fields['assetId']
        Kind = [uint32]11
        Sources = @($picture, $audio)
        Header = [uint32[]]@($width, $height, $fps, $frames, $rate, $channels)
        Size = [uint64](24 + $picture.Length + $audio.Length)
    }
}

# 固定幅 Font の正本。字形は同じディレクトリの A8 データを Unicode 順に収める
function Read-CueFont([IO.FileInfo]$File)
{
    $fields = Read-CueAssetFields $File @('formatVersion', 'assetId', 'source', 'first', 'count', 'width', 'height') @() 'formatVersion'
    $name = $fields['source']
    if ($name -notmatch '^[^./\\:][^/\\:]*\.a8$') { throw "Invalid glyph source: $name" }
    $source = [IO.FileInfo]::new((Join-Path $File.DirectoryName $name))
    [uint32]$first = $fields['first']
    [uint32]$count = $fields['count']
    [uint32]$width = $fields['width']
    [uint32]$height = $fields['height']
    if ($first -gt 0x10ffff -or !$count -or $count -gt 0x110000 - $first -or
        ($first -lt 0xe000 -and $first + $count -gt 0xd800) -or !$width -or !$height -or
        $width -gt 4096 -or $height -gt 4096 -or !$source.Exists -or
        $source.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint) -or $source.Length -gt 64MB -or
        $source.Length -ne [uint64]$count * $width * $height)
    {
        throw "Invalid glyph range or payload: $($File.FullName)"
    }
    return @{
        AssetId = $fields['assetId']
        Kind = [uint32]10
        Sources = @($source)
        Header = [uint32[]]@($first, $count, $width, $height)
        Size = [uint64](16 + $source.Length)
    }
}

# WAV/Ogg の送出情報を読み、Editor と同じ Decoder が実尺を確認した音源を Pack Writer に渡す
function Read-CueAudio([IO.FileInfo]$File)
{
    $required = @('formatVersion', 'assetId', 'source')
    $optional = @('loopStartFrame', 'loopEndFrame')
    $fields = Read-CueAssetFields $File $required $optional 'formatVersion'
    $relative = $fields['source']
    if ($relative.Contains([char]0) -or $relative.IndexOfAny([char[]]'\:') -ge 0)
    {
        throw "Audio source must be a relative path: $($File.FullName)"
    }
    $path = $File.DirectoryName
    foreach ($part in $relative.Split('/'))
    {
        if (-not $part -or $part.EndsWith('.') -or $part.EndsWith(' '))
        {
            throw "Invalid audio source component: $($File.FullName) -> $relative"
        }
        $path = Join-Path $path $part
        $attributes = [IO.File]::GetAttributes($path)
        if ($attributes.HasFlag([IO.FileAttributes]::ReparsePoint))
        {
            throw "Audio source links are not supported: $path"
        }
    }
    $source = [IO.FileInfo]::new($path)
    [uint32]$encoding = switch ($source.Extension.ToLowerInvariant())
    {
        '.wav' { 1 }
        '.ogg' { 2 }
        default { throw "Unsupported audio source format: $path" }
    }
    # AudioClip.h と同じ全量デコードの上限を Pack の作成前に確認する
    if ($encoding -eq 1 -and $source.Length -gt 16MB)
    {
        throw "WAV exceeds 16 MiB. Use streaming Ogg Vorbis: $path"
    }
    $minSize = if ($encoding -eq 1) { 44 } else { 27 }
    if (-not $source.Exists -or $source.Length -lt $minSize -or $source.Length -gt $maxAudioSize)
    {
        throw "Invalid audio source size: $path"
    }
    $stream = $source.OpenRead()
    try
    {
        $prefix = [byte[]]::new(12)
        $stream.ReadExactly($prefix, 0, $prefix.Length)
        $tag = [Text.Encoding]::ASCII.GetString($prefix, 0, 4)
        if (($encoding -eq 1 -and ($tag -cne 'RIFF' -or
                [Text.Encoding]::ASCII.GetString($prefix, 8, 4) -cne 'WAVE')) -or
            ($encoding -eq 2 -and $tag -cne 'OggS'))
        {
            throw "Invalid audio source signature: $path"
        }
    }
    finally { $stream.Dispose() }
    [uint64]$loopStart = 0
    [uint64]$loopEnd = 0
    $numberStyle = [Globalization.NumberStyles]::None
    if (($fields.ContainsKey('loopStartFrame') -and
            -not [uint64]::TryParse($fields['loopStartFrame'], $numberStyle, $culture, [ref]$loopStart)) -or
        ($fields.ContainsKey('loopEndFrame') -and
            -not [uint64]::TryParse($fields['loopEndFrame'], $numberStyle, $culture, [ref]$loopEnd)) -or
        ($loopEnd -ne 0 -and $loopStart -ge $loopEnd))
    {
        throw "Invalid audio loop range: $($File.FullName)"
    }
    if (-not [IO.File]::Exists($AssetCooker))
    {
        throw "Audio loop validation requires CueAssetCooker: $($File.FullName)"
    }
    $previousEncoding = [Console]::OutputEncoding
    try
    {
        [Console]::OutputEncoding = $utf8
        $result = & $AssetCooker validate-audio --input $File.FullName
        $code = $LASTEXITCODE
    }
    finally
    {
        [Console]::OutputEncoding = $previousEncoding
    }
    $validation = ConvertFrom-Json -InputObject ($result -join "`n") -AsHashtable
    if ($code -ne 0 -or $validation.schemaVersion -ne 1 -or -not $validation.success)
    {
        throw "Audio validation failed: $($validation.message) ($($File.FullName))"
    }
    return @{
        AssetId = $fields['assetId']
        Kind = [uint32]8
        Source = $source
        Encoding = $encoding
        LoopStart = $loopStart
        LoopEnd = $loopEnd
        Size = [uint64]($audioHeaderSize + $source.Length)
    }
}

# C++ が検証した Model の Header を保持し、Pack へ転送する直前に同じ Header か照合する
function Get-CueModelPayload([IO.FileInfo]$File, $Record)
{
    if ($File.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint))
    {
        throw "Cooked Model location changed: $($File.FullName)"
    }
    $reader = [IO.BinaryReader]::new($File.OpenRead())
    try
    {
        $header = [Convert]::FromHexString($Record.header)
        if ($Record.formatVersion -notin @(1, 2, 3, 4, 5, 6) -or
            $Record.materialIds -isnot [Array] -or $header.Length -lt 96)
        {
            throw "Invalid Cooked Model catalog entry: $($Record.id)"
        }
        $actual = $reader.ReadBytes($header.Length)
        if ($reader.BaseStream.Length -ne $Record.fileSize -or [Convert]::ToHexString($actual) -cne $Record.header)
        {
            throw "Cooked Model header changed: $($File.FullName)"
        }
        return @{
            Kind = [uint32]3; FormatVersion = [uint32]$Record.formatVersion
            MaterialIds = $Record.materialIds; Cooked = $File; ClipCount = [uint32]$Record.clipCount
            Size = [uint64]$Record.fileSize; Header = $Record.header; HeaderLength = $header.Length
        }
    }
    finally { $reader.Dispose() }
}

# Scene と Prefab の Slot ID は Model 側の永続 ID と同じ規則を使う
function Test-CueMaterialSlotKey([string]$Key)
{
    $slotId = $Key.Substring('material.slot.'.Length)
    return $slotId -ceq 'default' -or ($slotId -cmatch $idPattern -and $slotId -cne $nilId)
}

# Catalog と同じ検証結果から描画 Asset を受け取り、PowerShell は変換と Pack の組み立てを担う
function Add-CueRenderAssets($Assets, [string]$Tool, [string]$Content, $TableSources)
{
    if (-not [IO.File]::Exists($Tool))
    {
        throw 'Render assets require CueAssetCooker'
    }
    # Tool は UTF-8 の JSON を返す。日本語の Content 名をコードページに依存させない
    $previousEncoding = [Console]::OutputEncoding
    try
    {
        [Console]::OutputEncoding = $utf8
        $result = & $Tool catalog-render-assets --content ([IO.Path]::GetFullPath($Content))
        $code = $LASTEXITCODE
    }
    finally
    {
        [Console]::OutputEncoding = $previousEncoding
    }
    # 起動自体に失敗した場合は空の JSON を解析せず、OS から返った終了コードを残す
    if ([string]::IsNullOrWhiteSpace($result -join "`n"))
    {
        throw "CueAssetCooker returned no render asset catalog (exit code $code): $Tool"
    }
    $manifest = ConvertFrom-Json -InputObject ($result -join "`n") -AsHashtable -Depth 4
    if ($code -ne 0 -or -not $manifest.success)
    {
        throw "Render asset catalog failed: $($manifest.message)"
    }
    if ($manifest.schemaVersion -notin @(2, 3) -or $manifest.assets -isnot [Array] -or
        $manifest.assets.Count + $Assets.Count -gt 65536)
    {
        throw 'Invalid render asset catalog'
    }
    if ($PlanOnly)
    {
        foreach ($table in $manifest.tableSources)
        {
            $TableSources.Add($table.id, $table)
        }
    }
    foreach ($record in $manifest.assets)
    {
        $source = [IO.FileInfo]::new($record.source)
        switch ($record.kind)
        {
            1 { $asset = @{ Kind = [uint32]1; Source = $source; ColorSpace = $record.colorSpace
                           IncludeInPackage = $record.includeInPackage } }
            2 {
                $formatVersion = $record.formatVersion ?? 1
                $mapId = if ($record.Contains('metallicRoughnessTextureId')) { $record.metallicRoughnessTextureId }
                # v4 の Alpha 設定は Metallic/Roughness Map の有無と独立する
                if ($formatVersion -notin @(1, 2, 3, 4, 5, 6, 7) -or
                    ($formatVersion -lt 4 -and ($formatVersion -eq 3) -ne [bool]$mapId))
                {
                    throw "Unknown Material format version or missing map: $($record.id)"
                }
                # 同一 ORM 画像や発光と共用する画像は Pack に同じ ID を重ねて登録しない
                $normalId = if ($formatVersion -ge 5) { $record.normalTextureId }
                $emissiveId = if ($formatVersion -ge 5) { $record.emissiveTextureId }
                $occlusionId = if ($formatVersion -ge 5) { $record.occlusionTextureId }
                $directionId = if ($formatVersion -ge 6) { $record.anisotropyTextureId }
                $coatId = if ($formatVersion -ge 6) { $record.coatNormalTextureId }
                [string[]]$textureIds = @($record.textureId, $mapId, $normalId, $emissiveId, $occlusionId, $directionId, $coatId |
                    Where-Object { $_ } | Select-Object -Unique)
                [Array]::Sort($textureIds, [StringComparer]::Ordinal)
                $asset = @{ Kind = [uint32]2; FormatVersion = [uint32]$formatVersion
                            Material = $utf8.GetBytes($record.definition)
                            MaterialHlsl = $record.materialHlsl
                            TextureIds = $textureIds; MetallicRoughnessTextureId = $mapId
                            AnisotropyTextureId = $directionId; CoatNormalTextureId = $coatId
                            NormalTextureId = $normalId; OcclusionTextureId = $occlusionId; EmissiveTextureId = $emissiveId }
            }
            3 { $asset = Get-CueModelPayload $source $record }
            9 {
                $definition = $utf8.GetBytes($record.definition)
                # 旧 SDK Tool の単一 Texture 形式も再利用できる。新形式の ID は Tool が重複を排除して整列する
                if ($manifest.schemaVersion -eq 3 -and $record.textureIds -isnot [Array])
                {
                    throw "Effect texture references must be an array: $($record.id)"
                }
                [string[]]$textureIds = @(if ($manifest.schemaVersion -eq 3) { $record.textureIds }
                                         else { $record.textureId | Where-Object { $_ } })
                # 旧版の Tool には子 Effect と Audio の項目がない。索引順は型で分けず Asset ID に揃える
                $typed = [Collections.Generic.SortedDictionary[string,uint32]]::new([StringComparer]::Ordinal)
                foreach ($textureId in $textureIds) { $typed.Add($textureId, 1) }
                $kinds = @{ materialIds = 2; modelIds = 3; audioIds = 8; effectIds = 9 }
                foreach ($name in $kinds.Keys)
                {
                    if (-not $record.Contains($name)) { continue }
                    if ($record[$name] -isnot [Array]) { throw "Invalid $name for Effect: $($record.id)" }
                    $kind = $kinds[$name]
                    foreach ($reference in $record[$name]) { $typed.Add($reference, $kind) }
                }
                $asset = @{ Kind = [uint32]9; Effect = $definition; Size = [uint64]$definition.Length
                            TypedReferences = $typed }
            }
            default { throw "Unknown render asset kind: $($record.kind)" }
        }
        if ($Assets.ContainsKey($record.id)) { throw "Duplicate Asset ID: $($record.id) ($source)" }
        $asset.IndexSource = $source.FullName
        if ($PlanOnly) { $asset.PlanPath = $source.FullName }
        $Assets.Add($record.id, $asset)
    }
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
            throw "$Label size is invalid: $($File.FullName) ($($stream.Length) bytes, expected $MinimumSize..$MaximumSize)"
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
    [string]$Cooker, [string]$Content, [string]$OutputDirectory, $TableSources)
{
    if (-not $Cooker -or -not [IO.Path]::IsPathFullyQualified($Cooker) -or -not [IO.File]::Exists($Cooker))
    {
        throw 'CueAssetCooker is required to cook registered data tables'
    }
    $directory = Join-Path $OutputDirectory ('.tables-' + [Guid]::NewGuid().ToString('N'))
    [IO.Directory]::CreateDirectory($directory) | Out-Null
    try
    {
        $previousEncoding = [Console]::OutputEncoding
        try
        {
            [Console]::OutputEncoding = $utf8
            $result = & $Cooker cook-tables --content ([IO.Path]::GetFullPath($Content)) --output $directory
            $code = $LASTEXITCODE
        }
        finally
        {
            [Console]::OutputEncoding = $previousEncoding
        }
        if ($code -ne 0)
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
            $asset = @{ Kind = [uint32]7; Table = $bytes; Size = [uint64]$bytes.Length }
            if ($PlanOnly)
            {
                if (-not $TableSources.ContainsKey($id)) { throw "Data table definition changed: $id" }
                $asset.PlanPath = $TableSources[$id].source
                $asset.PlanNames = $TableSources[$id].namesId
            }
            $Assets.Add($id, $asset)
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

# Script の動的参照は型を保って検証し、起動時に先読みする直接依存から分離する
function Add-CueScriptReference($References, [string]$Key, [string]$Value)
{
    if ($Key.Contains('.property.', [StringComparison]::Ordinal) -and
        $Value -cmatch '^(asset|scene|prefab):(.+)$')
    {
        [void]$References.Add($Value)
    }
}

# 一時ファイルを使い、Play と同じ順序で配置を更新してから素材依存を収集する
function Expand-CueDefinition([IO.FileInfo]$File, [byte[]]$Bytes, [string]$Kind)
{
    if (!$AssetCooker -or ![IO.Path]::IsPathFullyQualified($AssetCooker) -or ![IO.File]::Exists($AssetCooker))
    {
        throw "CueAssetCooker is required to expand Nested Prefab: $($File.FullName)"
    }
    $snapshot = [IO.Path]::GetTempFileName()
    try
    {
        [IO.File]::WriteAllBytes($snapshot, $bytes)
        $result = & $AssetCooker "expand-$Kind" --content $ContentRoot --input $snapshot
        $status = $LASTEXITCODE
        $response = $result | ConvertFrom-Json
        if ($status -ne 0 -or $response.schemaVersion -ne 1 -or $response.success -ne $true)
        {
            throw "Nested Prefab $($response.message) in $($File.FullName)"
        }
        return ,(Read-CueBoundedFile ([IO.FileInfo]::new($snapshot)) 1 $maxSceneSize $Kind)
    }
    finally
    {
        [IO.File]::Delete($snapshot)
    }
}

# Prefab の識別子、親子関係、直接依存を検証したうえで、元の UTF-8 本文を保持する
function Read-CuePrefab([IO.FileInfo]$File)
{
    # 制作時と同じ本文サイズを上限とし、親参照は後段で各枝を一度だけ検証する
    $bytes = Read-CueBoundedFile $File 1 $maxSceneSize 'Prefab'
    try { $content = $utf8.GetString($bytes) }
    catch [Text.DecoderFallbackException] { throw "Invalid Prefab UTF-8: $($File.FullName)" }
    if ($content.StartsWith([char]0xfeff)) { $content = $content.Substring(1) }
    if ($content.Contains([char]0)) { throw "Invalid Prefab NUL character: $($File.FullName)" }
    # 展開前の参照は制作時の依存表示だけに使う。Script の遅延参照とは異なり、循環はここで拒否する
    $parts = [Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal)
    if ($content -cmatch '(?m)^[ \t]*prefabVersion[ \t]*=[ \t]*(?:21|22)[ \t]*\r?$')
    {
        foreach ($link in [regex]::Matches($content, '(?m)^[ \t]*prefab\.link[ \t]*=[ \t]*[^|\r\n]+\|([^|\r\n]+)\|'))
        {
            [void]$parts.Add($link.Groups[1].Value)
        }
        $bytes = Expand-CueDefinition $File $bytes 'prefab'
        $content = $utf8.GetString($bytes)
    }

    $header = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
    $parents = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
    $objectFields = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $hasPhysics = $false
    $hasController = $false
    $hasSpline = $false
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
            if ($header['prefabVersion'] -cnotin @('2', '3', '4', '5', '6', '7', '8', '9', '10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20'))
            {
                throw "Prefab Script Component requires prefabVersion=2 or later: $($File.FullName)"
            }
            Add-CueScriptReference $scriptAssets $key $value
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
        if ($key -clike 'collider.*' -or $key -clike 'rigidBody.*')
        {
            $hasPhysics = $true
        }
        if ($key -cin @('collider.shape', 'collider.halfExtents', 'collider.offset', 'collider.radius',
                        'collider.halfHeight', 'collider.isTrigger', 'rigidBody.motion', 'rigidBody.mass',
                        'rigidBody.useGravity'))
        {
            if ($header['prefabVersion'] -cnotin @('3', '4', '5', '6', '7', '8', '9', '10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20'))
            {
                throw "Prefab Physics Component requires prefabVersion=3 or later: $($File.FullName)"
            }
            if ($key -ceq 'collider.shape' -and $value -cin @('mesh', 'box2d') -and $header['prefabVersion'] -cnotin @('14', '15', '16', '17', '18', '19', '20'))
            {
                throw "Prefab mesh and 2D colliders require prefabVersion=14 or later: $($File.FullName)"
            }
            continue
        }
        if ($key -cin @('pointLight.color', 'pointLight.intensity', 'pointLight.range'))
        {
            if ($header['prefabVersion'] -cnotin @('4', '5', '6', '7', '8', '9', '10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20'))
            {
                throw "Prefab Point Light requires prefabVersion=4 or later: $($File.FullName)"
            }
            continue
        }
        if ($key -ceq 'pointLight.castsShadow')
        {
            if ($header['prefabVersion'] -cnotin @('12', '13', '14', '15', '16', '17', '18', '19', '20') -or $value -cnotin @('true', 'false'))
            {
                throw "Invalid Prefab Point Light shadow or prefabVersion: $($File.FullName)"
            }
            continue
        }
        if ($key -cin @('directionalLight.color', 'directionalLight.intensity'))
        {
            if ($header['prefabVersion'] -cnotin @('8', '9', '10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20'))
            {
                throw "Prefab Directional Light requires prefabVersion=8 or later: $($File.FullName)"
            }
            continue
        }
        if ($key -ceq 'directionalLight.castsShadow')
        {
            if ($header['prefabVersion'] -cnotin @('9', '10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20') -or $value -cnotin @('true', 'false'))
            {
                throw "Invalid Prefab Directional Light shadow or prefabVersion: $($File.FullName)"
            }
            continue
        }
        if ($key -cin @('spotLight.color', 'spotLight.intensity', 'spotLight.range', 'spotLight.innerAngleDegrees',
                       'spotLight.outerAngleDegrees'))
        {
            if ($header['prefabVersion'] -cnotin @('10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20'))
            {
                throw "Prefab Spot Light requires prefabVersion=10 or later: $($File.FullName)"
            }
            continue
        }
        if ($key -ceq 'spotLight.castsShadow')
        {
            if ($header['prefabVersion'] -cnotin @('11', '12', '13', '14', '15', '16', '17', '18', '19', '20') -or $value -cnotin @('true', 'false'))
            {
                throw "Invalid Prefab Spot Light shadow or prefabVersion: $($File.FullName)"
            }
            continue
        }
        if ($key.StartsWith('audio.', [StringComparison]::Ordinal) -and
            $header['prefabVersion'] -cnotin @('5', '6', '7', '8', '9', '10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20'))
        {
            throw "Prefab Audio Source requires prefabVersion=5 or later: $($File.FullName)"
        }
        if ($key -ceq 'mesh.modelMeshIndex')
        {
            [uint32]$meshIndex = 0
            if ($header['prefabVersion'] -cnotin @('7', '8', '9', '10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20') -or $value -cnotmatch '^[0-9]+$' -or
                -not [uint32]::TryParse($value, [ref]$meshIndex))
            {
                throw "Invalid Prefab model mesh index or prefabVersion: $($File.FullName)"
            }
            continue
        }
        if ($key -cin @('navigation.settings', 'audio.settings', 'collider.continuousTrigger', 'collider.triggerLayers'))
        {
            if ($header['prefabVersion'] -cnotin @('17', '18', '19', '20') -or
                ($key -ceq 'collider.continuousTrigger' -and $value -cnotin @('0', '1')))
            {
                throw "Invalid Prefab component '$key' or prefabVersion: $($File.FullName)"
            }
            continue
        }
        if ($key -ceq 'material.decal')
        {
            if ($header['prefabVersion'] -cnotin @('16', '17', '18', '19', '20') -or $value -cne 'true')
            {
                throw "Invalid Prefab decal: $($File.FullName)"
            }
            continue
        }
        if ($key -cin @('spline.path', 'spline.motion', 'camera.rail'))
        {
            if ($header['prefabVersion'] -cne '20' -or !$value)
            {
                throw "Invalid Prefab spline: $($File.FullName)"
            }
            $hasSpline = $true
            continue
        }
        if ($key -ceq 'navigation.options')
        {
            if ($header['prefabVersion'] -cnotin @('19', '20') -or !$value) {
                throw "Invalid Prefab navigation extension: $($File.FullName)"
            }
            continue
        }
        if ($key -cin @('mesh.controllerId', 'mesh.controller'))
        {
            $hasController = $true
            if ($header['prefabVersion'] -cnotin @('18', '19', '20') -or !$value) {
                throw "Invalid controller or prefabVersion: $($File.FullName)"
            }
            continue
        }
        if ($key -cin @('mesh.locomotion', 'collider.layer'))
        {
            if ($header['prefabVersion'] -cnotin @('15', '16', '17', '18', '19', '20'))
            {
                throw "Prefab locomotion and collider layers require prefabVersion=15: $($File.FullName)"
            }
            continue
        }
        if ($key -cin @('mesh.animation', 'line.renderer'))
        {
            if ($header['prefabVersion'] -cnotin @('14', '15', '16', '17', '18', '19', '20'))
            {
                throw "Prefab animation and lines require prefabVersion=14 or later: $($File.FullName)"
            }
            continue
        }
        $isMaterialSlot = $key.StartsWith('material.slot.', [StringComparison]::Ordinal)
        if ($isMaterialSlot -and ($header['prefabVersion'] -cnotin @('6', '7', '8', '9', '10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20') -or
                                  -not (Test-CueMaterialSlotKey $key)))
        {
            throw "Invalid Prefab Material Slot '$key' or prefabVersion: $($File.FullName)"
        }
        if ($key -cin @('effect.assetId', 'effect.playOnStart') -and
            ($header['prefabVersion'] -cnotin @('13', '14', '15', '16', '17', '18', '19', '20') -or ($key -ceq 'effect.playOnStart' -and $value -cnotin @('true', 'false'))))
        {
            throw "Invalid Prefab Effect or prefabVersion: $($File.FullName)"
        }
        if ($key -cin @('ui.element', 'ui.text', 'ui.textureAssetId') -and $header['prefabVersion'] -cnotin @('14', '15', '16', '17', '18', '19', '20'))
        {
            throw "Game UI requires prefabVersion=14 or later: $($File.FullName)"
        }
        if (-not $isMaterialSlot -and $key -cnotin @('mesh.assetId', 'material.assetId', 'audio.clipAssetId',
                                                    'effect.assetId', 'ui.textureAssetId'))
        {
            # Prefab の既知キーだけを通す。Component の値は実体化と共通の C++ Parser が検証する
            if ($key -cnotin @('name', 'active', 'transform.position', 'transform.rotation', 'transform.scale',
                              'camera.projection', 'camera.fovYRadians', 'camera.near', 'camera.far',
                              'audio.volume', 'audio.playOnStart', 'audio.loop', 'effect.playOnStart',
                              'ui.element', 'ui.text'))
            {
                throw "Unknown Prefab object field '$key': $($File.FullName)"
            }
            continue
        }
        if ($key -ceq 'mesh.assetId' -and $value -cin $builtinMeshIds) { continue }
        if ($value -cnotmatch $idPattern -or $value -ceq $nilId)
        {
            throw "Invalid Prefab asset ID '$value' for '$key': $($File.FullName)"
        }
        [uint32]$kind = if ($key -ceq 'mesh.assetId') { 3 }
                        elseif ($key -ceq 'audio.clipAssetId') { 8 }
                        elseif ($key -ceq 'effect.assetId') { 9 }
                        elseif ($key -ceq 'ui.textureAssetId') { 1 }
                        else { 2 }
        if ($references.ContainsKey($value) -and $references[$value] -ne $kind)
        {
            throw "Prefab refers to Asset ID '$value' with different types: $($File.FullName)"
        }
        $references[$value] = $kind
    }

    if ($header['prefabVersion'] -cnotin @('1', '2', '3', '4', '5', '6', '7', '8', '9', '10', '11', '12', '13', '14', '15', '16', '17', '18', '19', '20') -or
        $header['prefabId'] -cnotmatch $idPattern -or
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

    $controllerClips = if ($hasPhysics -or $hasController -or $hasSpline)
    {
        Read-CueValidation $File $bytes '--prefab' $hasController $hasSpline
    }
    return @{
        AssetId = $header['prefabId']
        Kind = [uint32]6
        Prefab = $bytes
        NestedPrefabs = $parts
        Size = [uint64]$bytes.Length
        Source = $File
        TypedReferences = $references
        References = $references.Keys
        ScriptAssets = $scriptAssets
        ControllerClips = $controllerClips
    }
}

# Scene 本文と、描画開始時に必要な直接依存を同じ世代から取り出す
function Read-CueScene([IO.FileInfo]$File, [bool]$RequiresIdentity)
{
    $bytes = Read-CueBoundedFile $File 1 $maxSceneSize 'Scene'
    $content = $utf8.GetString($bytes)
    if ($content.StartsWith([char]0xfeff)) { $content = $content.Substring(1) }
    if ($content.Contains([char]0)) { throw "Invalid Scene text: $($File.FullName)" }
    if ($content -cmatch '(?m)^[ \t]*prefab\.baseline[ \t]*=')
    {
        $bytes = Expand-CueDefinition $File $bytes 'scene'
        $content = $utf8.GetString($bytes)
        if ($content.StartsWith([char]0xfeff)) { $content = $content.Substring(1) }
    }
    $id = $null
    $version = $null
    $skyboxTextureId = $null
    $diffuseIbl = $null
    $diffuseIblIntensity = $null
    $specularIbl = $null
    $specularIblIntensity = $null
    $timelineAssets = $null
    $hasPrefabLinks = $false
    $isObject = $false
    $hasPhysics = $false
    $hasController = $false
    $hasSpline = $false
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
        # 配置元は編集用の識別子。展開済みの Scene の読込に元 Prefab を要求しない
        if ($key -ceq 'prefab.baseline')
        {
            if ($isObject -or !$RequiresIdentity -or $version -lt 30 -or !$value)
            {
                throw "Invalid Scene prefab baseline: $($File.FullName)"
            }
            # 基準値内の旧 Asset ID は依存先に加えず、本文の整合性は Cooker で検証する
            $hasPrefabLinks = $true
            continue
        }
        if ($key -cin @('prefab.link', 'prefab.script'))
        {
            if (!$isObject -or !$RequiresIdentity -or $version -lt 29 -or !$value)
            {
                throw "Invalid Scene prefab link: $($File.FullName)"
            }
            $hasPrefabLinks = $true
            continue
        }
        if ($key -ceq 'timeline' -or $key -clike 'timeline.*')
        {
            if ($isObject -or !$RequiresIdentity -or $version -lt 28)
            {
                throw "Invalid Scene Timeline: $($File.FullName)"
            }
            $timelineAssets ??= [Collections.Generic.List[object]]::new()
            continue
        }
        if ($key -cin @('spline.path', 'spline.motion', 'camera.rail'))
        {
            if (!$isObject -or !$RequiresIdentity -or $version -lt 27 -or !$value)
            {
                throw "Invalid Scene spline: $($File.FullName)"
            }
            $hasSpline = $true
            continue
        }
        if ($key -cin @('navigation.bake', 'navigation.options') -and
            (!$RequiresIdentity -or $version -lt 26 -or !$value -or $isObject -eq ($key -ceq 'navigation.bake')))
        {
            throw "Invalid navigation extension: $($File.FullName)"
        }
        if (-not $isObject -and $key -ceq 'audio.mixer' -and $RequiresIdentity -and $version -lt 24)
        {
            throw "Audio mixer settings require formatVersion=24: $($File.FullName)"
        }
        if (-not $isObject -and $key -ceq 'skybox.textureAssetId')
        {
            if ($null -ne $skyboxTextureId -or $value -cnotmatch $idPattern -or $value -ceq $nilId)
            {
                throw "Invalid Scene SkyBox Texture: $($File.FullName)"
            }
            $skyboxTextureId = $value
            continue
        }
        if (-not $isObject -and $key -ceq 'skybox.diffuseIbl')
        {
            if ($null -ne $diffuseIbl -or $value -cnotin @('true', 'false'))
            {
                throw "Invalid Scene diffuse IBL setting: $($File.FullName)"
            }
            $diffuseIbl = $value
            continue
        }
        if (-not $isObject -and $key -ceq 'skybox.diffuseIblIntensity')
        {
            [single]$intensity = 0
            if ($null -ne $diffuseIblIntensity -or -not [single]::TryParse($value, [Globalization.NumberStyles]::Float,
                [Globalization.CultureInfo]::InvariantCulture, [ref]$intensity) -or
                -not [single]::IsFinite($intensity) -or $intensity -lt 0)
            {
                throw "Invalid Scene diffuse IBL intensity: $($File.FullName)"
            }
            $diffuseIblIntensity = $intensity
            continue
        }
        if (-not $isObject -and $key -ceq 'skybox.diffuseIblCoefficients')
        {
            throw "Cooked coefficients are not allowed in the source Scene: $($File.FullName)"
        }
        if (-not $isObject -and $key -ceq 'skybox.specularIbl')
        {
            if ($null -ne $specularIbl -or $value -cnotin @('true', 'false'))
            {
                throw "Invalid Scene specular IBL setting: $($File.FullName)"
            }
            $specularIbl = $value
            continue
        }
        if (-not $isObject -and $key -ceq 'skybox.specularIblIntensity')
        {
            [single]$intensity = 0
            if ($null -ne $specularIblIntensity -or -not [single]::TryParse($value, [Globalization.NumberStyles]::Float,
                [Globalization.CultureInfo]::InvariantCulture, [ref]$intensity) -or
                -not [single]::IsFinite($intensity) -or $intensity -lt 0)
            {
                throw "Invalid Scene specular IBL intensity: $($File.FullName)"
            }
            $specularIblIntensity = $intensity
            continue
        }
        if (-not $isObject -and $key -ceq 'skybox.specularIblCooked')
        {
            throw "Cooked specular IBL marker is not allowed in the source Scene: $($File.FullName)"
        }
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
                # 版の上限はここだけに置き、各機能では導入した最小の版を照合する
                if ($value -cnotmatch '^[1-9][0-9]?$' -or [int]$value -gt 30)
                {
                    throw "Scene ID or format version is invalid: $($File.FullName)"
                }
                $version = [int]$value
            }
            continue
        }
        if ($RequiresIdentity -and $key.StartsWith('script.', [StringComparison]::Ordinal))
        {
            Add-CueScriptReference $scriptAssets $key $value
        }
        $isMaterialSlot = $key.StartsWith('material.slot.', [StringComparison]::Ordinal)
        if ($isMaterialSlot -and ((-not (Test-CueMaterialSlotKey $key)) -or $value -cnotmatch $idPattern -or
                                 $value -ceq $nilId -or ($RequiresIdentity -and
                                     $version -lt 10)))
        {
            throw "Invalid Scene Material Slot '$key' or formatVersion: $($File.FullName)"
        }
        if ($RequiresIdentity -and $key -ceq 'mesh.modelMeshIndex')
        {
            [uint32]$meshIndex = 0
            if ($version -lt 11 -or $value -cnotmatch '^[0-9]+$' -or
                -not [uint32]::TryParse($value, [ref]$meshIndex))
            {
                throw "Invalid Scene model mesh index or formatVersion: $($File.FullName)"
            }
        }
        if ($RequiresIdentity -and $key -cin @('navigation.settings', 'audio.settings', 'collider.continuousTrigger', 'collider.triggerLayers') -and
            ($version -lt 24 -or ($key -ceq 'collider.continuousTrigger' -and $value -cnotin @('0', '1'))))
        {
            throw "Invalid Scene component '$key' or formatVersion: $($File.FullName)"
        }
        if ($key -ceq 'material.decal' -and ($version -lt 23 -or $value -cne 'true'))
        {
            throw "Invalid Scene decal: $($File.FullName)"
        }
        if ($key -cin @('mesh.controllerId', 'mesh.controller') -and
            (!$RequiresIdentity -or $version -lt 25 -or !$value))
        {
            throw "Invalid controller or scene version: $($File.FullName)"
        }
        if ($key -cin @('mesh.controllerId', 'mesh.controller')) { $hasController = $true }
        if ($RequiresIdentity -and $key -cin @('mesh.locomotion', 'collider.layer') -and $version -lt 22)
        {
            throw "Scene locomotion and collider layers require formatVersion=22: $($File.FullName)"
        }
        if ($RequiresIdentity -and $key -cin @('mesh.animation', 'line.renderer') -and $version -lt 21)
        {
            throw "Scene animation and lines require formatVersion=21 or later: $($File.FullName)"
        }
        if ($key -clike 'collider.*' -or $key -clike 'rigidBody.*')
        {
            $hasPhysics = $true
            # 依存だけを読む旧形式には Scene のヘッダーがない
            if (!$RequiresIdentity) { Assert-CuePhysicsField $File $key $value }
        }
        if ($RequiresIdentity -and $key -ceq 'collider.shape' -and $value -cin @('mesh', 'box2d') -and
            $version -lt 21)
        {
            throw "Scene mesh and 2D colliders require formatVersion=21 or later: $($File.FullName)"
        }
        if ($RequiresIdentity -and $key -ceq 'pointLight.castsShadow' -and
            ($version -lt 16 -or $value -cnotin @('true', 'false')))
        {
            throw "Invalid Scene Point Light shadow or formatVersion: $($File.FullName)"
        }
        if ($RequiresIdentity -and $key -cin @('directionalLight.color', 'directionalLight.intensity') -and
            $version -lt 12)
        {
            throw "Scene Directional Light requires formatVersion=12 or later: $($File.FullName)"
        }
        if ($RequiresIdentity -and $key -ceq 'directionalLight.castsShadow' -and
            ($version -lt 13 -or $value -cnotin @('true', 'false')))
        {
            throw "Invalid Scene Directional Light shadow or formatVersion: $($File.FullName)"
        }
        if ($RequiresIdentity -and $key -cin @('spotLight.color', 'spotLight.intensity', 'spotLight.range',
            'spotLight.innerAngleDegrees', 'spotLight.outerAngleDegrees') -and
            $version -lt 14)
        {
            throw "Scene Spot Light requires formatVersion=14 or later: $($File.FullName)"
        }
        if ($RequiresIdentity -and $key -ceq 'spotLight.castsShadow' -and
            ($version -lt 15 -or $value -cnotin @('true', 'false')))
        {
            throw "Invalid Scene Spot Light shadow or formatVersion: $($File.FullName)"
        }
        if ($key -cin @('effect.assetId', 'effect.playOnStart') -and
            (($RequiresIdentity -and $version -lt 17) -or
             ($key -ceq 'effect.playOnStart' -and $value -cnotin @('true', 'false')) -or
             ($key -ceq 'effect.assetId' -and ($value -cnotmatch $idPattern -or $value -ceq $nilId))))
        {
            throw "Invalid Scene Effect or formatVersion: $($File.FullName)"
        }
        if ($key -cin @('ui.element', 'ui.text', 'ui.textureAssetId') -and $RequiresIdentity -and $version -lt 21)
        {
            throw "Game UI requires formatVersion=21 or later: $($File.FullName)"
        }
        if ($key -ceq 'ui.textureAssetId' -and ($value -cnotmatch $idPattern -or $value -ceq $nilId))
        {
            throw "Invalid Game UI texture ID: $($File.FullName)"
        }
        $kind = if ($key -ceq 'material.assetId' -or $isMaterialSlot) { 2 }
                elseif ($key -ceq 'mesh.assetId' -and $value -cnotin $builtinMeshIds) { 3 }
                elseif ($key -ceq 'audio.clipAssetId' -and $value) { 8 }
                elseif ($key -ceq 'effect.assetId') { 9 }
                elseif ($key -ceq 'ui.textureAssetId') { 1 }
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
    if ($null -ne $skyboxTextureId)
    {
        # Scene の空は Material と別の直接依存として Package に収録する
        if (($RequiresIdentity -and $version -lt 18) -or $references.ContainsKey($skyboxTextureId))
        {
            throw "Invalid Scene SkyBox Texture or formatVersion: $($File.FullName)"
        }
        $references[$skyboxTextureId] = [uint32]1
    }
    if (($null -ne $diffuseIbl -or $null -ne $diffuseIblIntensity) -and
        ($null -eq $diffuseIbl -or $null -eq $diffuseIblIntensity -or $null -eq $skyboxTextureId -or
         ($RequiresIdentity -and $version -lt 19) -or
         (-not $RequiresIdentity -and $diffuseIbl -ceq 'true')))
    {
        throw "Invalid Scene diffuse IBL settings or formatVersion: $($File.FullName)"
    }
    if (($null -ne $specularIbl -or $null -ne $specularIblIntensity) -and
        ($null -eq $specularIbl -or $null -eq $specularIblIntensity -or $null -eq $skyboxTextureId -or
         ($RequiresIdentity -and $version -lt 20) -or (-not $RequiresIdentity -and $specularIbl -ceq 'true')))
    {
        throw "Invalid Scene specular IBL settings or formatVersion: $($File.FullName)"
    }
    if ($RequiresIdentity -and ($id -cnotmatch $idPattern -or $id -ceq $nilId -or
                                $version -lt 1))
    {
        throw "Scene ID or format version is invalid: $($File.FullName)"
    }
    $hasComponents = $hasSpline -or $hasPrefabLinks -or $null -ne $timelineAssets
    $controllerClips = if (($hasPhysics -or $hasController -or $hasComponents) -and $RequiresIdentity)
    {
        Read-CueValidation $File $bytes '--scene' $hasController $hasComponents $timelineAssets
    }
    $timelineSources = @{}
    foreach ($item in $timelineAssets)
    {
        # 欠落時に Script 由来と誤認せず、同じ素材を使う先頭のイベントを報告する
        if (!$timelineSources.ContainsKey($item.id)) { $timelineSources[$item.id] = $item.event }
        # Prefab は Script の生成と同じ遅延参照。起動 Scene の直接依存を再帰的に広げない
        if ($item.kind -ceq 'prefab')
        {
            [void]$scriptAssets.Add("prefab:$($item.id)")
            continue
        }
        $kind = switch -CaseSensitive ($item.kind)
        {
            'audio'  { 8 }
            'effect' { 9 }
            default  { throw "Invalid Timeline asset kind for event $($item.event): $($File.FullName)" }
        }
        [uint32]$existing = 0
        if ($references.TryGetValue($item.id, [ref]$existing) -and $existing -ne $kind)
        {
            throw "Conflicting Timeline reference for event $($item.event): $($File.FullName) -> $($item.id)"
        }
        $references[$item.id] = $kind
    }
    return @{
        AssetId = $id
        Kind = [uint32]4
        Scene = $bytes
        CookHeaderSize = 0L
        Size = [uint64]$bytes.Length
        Source = $File
        TypedReferences = $references
        References = $references.Keys
        ScriptAssets = $scriptAssets
        ControllerClips = $controllerClips
        TimelineSources = $timelineSources
        DiffuseIblTexture = if ($diffuseIbl -ceq 'true') { $skyboxTextureId } else { $null }
        SkyboxTexture = $skyboxTextureId
        SpecularIblEnabled = $specularIbl -ceq 'true'
    }
}

# 制作本文が上限ちょうどでも Cook 専用の IBL 行を追加できるよう、先頭行だけ別枠で数える
function Add-CueSceneCookHeader($Asset, [string]$SceneText, [string]$Header)
{
    $headerSize = $Asset.CookHeaderSize + $utf8.GetByteCount($Header)
    $bytes = $utf8.GetBytes($Header + $SceneText)
    if ($headerSize -gt $maxSceneCookHeaderSize -or ($bytes.Length - $headerSize) -gt $maxSceneSize)
    {
        throw "Scene exceeds its size limit after IBL Cook: $($Asset.Source.FullName)"
    }
    $Asset.CookHeaderSize = $headerSize
    $Asset.Scene = $bytes
    $Asset.Size = [uint64]$bytes.Length
}

# 明示収録は永続 ID と登録時の種別で照合し、ファイル名や配置の変更に追従する
function Read-CuePackageIncludes([string]$Content)
{
    $includes = [Collections.Generic.SortedDictionary[string,uint32]]::new([StringComparer]::Ordinal)
    $file = [IO.FileInfo]::new((Join-Path $Content 'PackageAssets.cueinclude'))
    if ([IO.Directory]::Exists($file.FullName)) { throw "Invalid PackageAssets.cueinclude: $($file.FullName)" }
    if (-not $file.Exists) { return ,$includes }
    $bytes = Read-CueBoundedFile $file 1 (4 * 1024 * 1024) 'PackageAssets.cueinclude'
    $text = $utf8.GetString($bytes)
    if ($text.StartsWith([char]0xFEFF)) { $text = $text.Substring(1) }
    $lines = $text -split '\r?\n'
    if ($lines[0] -cne 'formatVersion=1') { throw 'Invalid PackageAssets.cueinclude formatVersion' }
    for ($i = 1; $i -lt $lines.Length; ++$i)
    {
        $line = $lines[$i]
        if ($line.Length -eq 0 -and $i -eq $lines.Length - 1) { break }
        if ($line -cnotmatch '^asset\.([a-f0-9-]{36})=([12389])$')
        {
            throw "Invalid PackageAssets.cueinclude entry at line $($i + 1): $line"
        }
        $id = $Matches[1]
        $kind = [uint32]$Matches[2]
        if ($id -cnotmatch $idPattern -or $id -ceq $nilId -or $includes.Count -ge 65536 -or $includes.ContainsKey($id))
        {
            throw "Invalid or duplicate PackageAssets.cueinclude entry at line $($i + 1): $line"
        }
        $includes.Add($id, $kind)
    }
    return ,$includes
}

# Cook を始める前に ID と型を確定し、製品内の参照先が揃うことを確認する
$packageIncludes = Read-CuePackageIncludes $ContentRoot
$assets = [Collections.Generic.SortedDictionary[string,object]]::new([StringComparer]::Ordinal)
$startupFile = [IO.FileInfo]::new($StartupScene)
$startup = Read-CueScene $startupFile ([bool]$PackStartupScene)
$hasDataTables = $false
$tableSources = [Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)
$hasRenderAssets = $false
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
        if ($entry.Extension -iin @('.cuemeta', '.cuemat', '.cuemodel', '.cuefx'))
        {
            $hasRenderAssets = $true
            continue
        }
        elseif ($entry.Extension -ieq '.cuetable')
        {
            $hasDataTables = $true
            continue
        }
        elseif ($entry.Extension -ieq '.cuevideo')
        {
            $asset = Read-CueVideo $entry
            $id = $asset.AssetId
        }
        elseif ($entry.Extension -ieq '.cuefont')
        {
            $asset = Read-CueFont $entry
            $id = $asset.AssetId
        }
        elseif ($entry.Extension -ieq '.cuesound')
        {
            $asset = Read-CueAudio $entry
            $id = $asset.AssetId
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
        if ($PlanOnly) { $asset.PlanPath = if ($asset.Kind -eq 8) { $asset.Source.FullName } else { $entry.FullName } }
        $assets.Add($id, $asset)
        if ($assets.Count -gt 65536) { throw 'Too many assets for a single Cue asset pack' }
    }
}
if ($hasRenderAssets -or ($PlanOnly -and $hasDataTables))
{
    Add-CueRenderAssets $assets $AssetCooker $ContentRoot $tableSources
}
if ($PackStartupScene)
{
    if ($assets.ContainsKey($startup.AssetId)) { throw "Duplicate Asset ID for Startup Scene: $($startup.AssetId)" }
    if ($PlanOnly) { $startup.PlanPath = $startupFile.FullName }
    $assets.Add($startup.AssetId, $startup)
    # 検証済みの Scene／Prefab と同じ本文の要求数を、Geometry を展開せずに得た Model ごとの Clip 数と照合する
    foreach ($definition in $assets.Values)
    {
        foreach ($requirement in $definition.ControllerClips)
        {
            $model = $assets[$requirement.id]
            if (!$model -or $model.Kind -ne 3 -or $model.ClipCount -lt $requirement.minimum)
            {
                throw "Invalid Controller Clip in $($definition.Source.FullName): Model $($requirement.id) requires $($requirement.minimum) clips"
            }
        }
    }
}
$outputDirectory = [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($OutputFile))
if ($hasDataTables)
{
    if (-not $PackStartupScene)
    {
        throw 'Registered data tables require -PackStartupScene'
    }
    Add-CueCookedTables $assets $AssetCooker $ContentRoot $outputDirectory $tableSources
}
# 起動依存には含めない Script の参照元も、プレビューでは直接の利用元として表示する
$referrers = [Collections.Generic.Dictionary[string,object]]::new([StringComparer]::Ordinal)
function Add-CuePlanReference([string]$Id, [string]$Referrer)
{
    if (-not $Id -or -not $Referrer) { return }
    if (-not $referrers.ContainsKey($Id))
    {
        $referrers.Add($Id, [Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal))
    }
    [void]$referrers[$Id].Add($Referrer)
}

# 選別の入口だけを区別し、明示指定と自動収録で同じ依存解決・検証を行う
$selected = [Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal)
$reasons = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
$pending = [Collections.Generic.Queue[string]]::new()
function Select-CuePackageAsset([string]$Id, [string]$Reason)
{
    if ($selected.Add($Id))
    {
        $reasons.Add($Id, $Reason)
        if ($assets[$Id].Kind -in @(2, 3, 9)) { $pending.Enqueue($Id) }
    }
    elseif ($Reason -ceq 'dependency' -and $reasons[$Id] -ceq 'explicit')
    {
        # 明示された親が残る限り、その子は単独の明示指定を外しても収録される
        $reasons[$Id] = 'dependency'
    }
}

function Resolve-CuePackageDependencies()
{
    while ($pending.Count)
    {
        $id = $pending.Dequeue()
        $asset = $assets[$id]
        if ($asset.Kind -eq 9)
        {
            foreach ($child in $asset.TypedReferences.GetEnumerator())
            {
                if (-not $assets.ContainsKey($child.Key) -or $assets[$child.Key].Kind -ne $child.Value)
                {
                    throw "Effect dependency is missing or has the wrong type: $id -> $($child.Key)"
                }
                Select-CuePackageAsset $child.Key 'dependency'
            }
        }
        elseif ($asset.Kind -eq 3)
        {
            foreach ($materialId in $asset.MaterialIds)
            {
                if (-not $assets.ContainsKey($materialId) -or $assets[$materialId].Kind -ne 2)
                {
                    throw "$id Material is missing or has the wrong type: $materialId"
                }
                Select-CuePackageAsset $materialId 'dependency'
            }
        }
        else
        {
            foreach ($textureId in $asset.TextureIds)
            {
                if (-not $assets.ContainsKey($textureId) -or $assets[$textureId].Kind -ne 1)
                {
                    throw "Material texture is missing or has the wrong type: $textureId (referenced by $id)"
                }
                if ($textureId -ceq $asset.MetallicRoughnessTextureId -and $assets[$textureId].ColorSpace -cne 'Linear')
                {
                    throw "Metallic/Roughness texture must be Linear: $textureId (referenced by $id)"
                }
                if ($textureId -cin @($asset.NormalTextureId, $asset.OcclusionTextureId, $asset.AnisotropyTextureId,
                                     $asset.CoatNormalTextureId) -and $assets[$textureId].ColorSpace -cne 'Linear')
                {
                    throw "Normal, AO and anisotropy textures must be Linear: $textureId (referenced by $id)"
                }
                if ($textureId -ceq $asset.EmissiveTextureId -and $assets[$textureId].ColorSpace -cne 'sRGB')
                {
                    throw "Emissive texture must be sRGB: $textureId (referenced by $id)"
                }
                Select-CuePackageAsset $textureId 'dependency'
            }
        }
    }
}

foreach ($entry in $assets.GetEnumerator())
{
    if ($entry.Value.Kind -in @(7, 10, 11)) { Select-CuePackageAsset $entry.Key 'automatic' }
    if ($entry.Value.Kind -eq 1 -and $entry.Value.IncludeInPackage) { Select-CuePackageAsset $entry.Key 'legacy' }
    if ($PlanOnly)
    {
        # 未収録の Material なども含め、推移依存に置き換えず直接の参照元を残す
        $references = switch ($entry.Value.Kind)
        {
            2 { $entry.Value.TextureIds }
            3 { $entry.Value.MaterialIds }
            4 { $entry.Value.References }
            6 { $entry.Value.References; $entry.Value.NestedPrefabs }
            7 { $entry.Value.PlanNames }
            9 { $entry.Value.TypedReferences.Keys }
        }
        foreach ($reference in $references) { Add-CuePlanReference $reference $entry.Key }
    }
}
# Scene と Prefab の依存をすべて収録し、各 Scene の索引には自身の直接参照だけを保存する
$definitions = if ($PackStartupScene) { $assets.Values | Where-Object Kind -in @(4, 6) } else { $startup }
foreach ($definition in $definitions)
{
    if ($PackStartupScene) { Select-CuePackageAsset $definition.AssetId 'automatic' }
    $source = $definition.Source.FullName
    foreach ($reference in $definition.TypedReferences.GetEnumerator())
    {
        $id = $reference.Key
        if (-not $assets.ContainsKey($id) -or $assets[$id].Kind -ne $reference.Value)
        {
            $type = if ($reference.Value -eq 1) { 'Texture' }
                    elseif ($reference.Value -eq 3) { 'Model' }
                    elseif ($reference.Value -eq 8) { 'Audio' }
                    elseif ($reference.Value -eq 9) { 'Effect' }
                    else { 'Material' }
            if ($definition.Kind -eq 4 -and $definition.TimelineSources.ContainsKey($id))
            {
                throw "Timeline $type is missing or has the wrong type (event $($definition.TimelineSources[$id])): $source -> $id"
            }
            throw "$type is missing or has the wrong type: $source -> $id"
        }
        Select-CuePackageAsset $id 'automatic'
    }
    # Script の参照先は必要になった時点で取得できるよう収録し、Scene の直接依存へは加えない
    foreach ($typedId in $definition.ScriptAssets)
    {
        $tag, $id = $typedId.Split(':', 2)
        if ($tag -cne 'asset')
        {
            # Scene と Prefab 自体は全件収録する。循環し得る遅延参照を起動時の依存にしない
            $expected = if ($tag -ceq 'scene') { 4 } else { 6 }
            if (-not $assets.ContainsKey($id) -or $assets[$id].Kind -ne $expected)
            {
                if ($tag -ceq 'prefab' -and $definition.Kind -eq 4 -and $definition.TimelineSources.ContainsKey($id))
                {
                    throw "Timeline prefab is missing or has the wrong type (event $($definition.TimelineSources[$id])): $source -> $id"
                }
                throw "Script $tag is missing or has the wrong type: $source -> $id"
            }
            if ($PlanOnly) { Add-CuePlanReference $id $definition.AssetId }
            continue
        }
        if ($id -cin $builtinMeshIds) { continue }
        $audioId = $null
        if ($id.StartsWith('audio:', [StringComparison]::Ordinal))
        {
            $audioId = $id.Substring(6)
        }
        $referenceId = $audioId ?? $id
        if (-not $assets.ContainsKey($referenceId) -or $assets[$referenceId].Kind -notin @(1, 2, 3, 7, 8, 9) -or
            ($null -ne $audioId -and $assets[$referenceId].Kind -ne 8))
        {
            throw "Script Asset is missing or has the wrong type: $source -> $id"
        }
        if ($PlanOnly) { Add-CuePlanReference $referenceId $definition.AssetId }
        Select-CuePackageAsset $referenceId 'automatic'
    }
}
Resolve-CuePackageDependencies

# 自動収録を先に確定し、明示を外した後も必要な Asset の理由を維持する
$planIssues = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
foreach ($entry in $packageIncludes.GetEnumerator())
{
    $id = $entry.Key
    if (-not $assets.ContainsKey($id) -or $assets[$id].Kind -ne $entry.Value)
    {
        $issue = if ($assets.ContainsKey($id)) { 'mismatch' } else { 'missing' }
        if (-not $PlanOnly)
        {
            throw "PackageAssets.cueinclude $issue for $id (expected kind $($entry.Value))"
        }
        # 種別違いの実体が別の正しい明示指定から依存として選ばれる場合も、解除用の診断は残す
        $planIssues.Add($id, $issue)
        continue
    }
    Select-CuePackageAsset $id 'explicit'
}
Resolve-CuePackageDependencies

if ($PackStartupScene -and $selected.Count -gt 65536) { throw 'Too many assets for a single Cue asset pack' }
if ($PlanOnly)
{
    # Asset ID 順に未収録分・解除可能な不整合も表示する。Texconv と Pack Writer は起動しない
    $ids = [Collections.Generic.SortedSet[string]]::new($assets.Keys, [StringComparer]::Ordinal)
    $ids.UnionWith($packageIncludes.Keys)
    $lines = [Collections.Generic.List[string]]::new()
    $lines.Add('formatVersion=1')
    foreach ($id in $ids)
    {
        $explicit = [int]$packageIncludes.ContainsKey($id)
        $reason = $planIssues[$id] ?? $reasons[$id] ?? 'unused'
        $parents = $referrers[$id] -join ','
        if ($reason -cin @('missing', 'mismatch'))
        {
            $kind = $packageIncludes[$id]
            $included = 0
            $path = ''
        }
        else
        {
            $asset = $assets[$id]
            $kind = $asset.Kind
            $included = [int]$selected.Contains($id)
            $path = [IO.Path]::GetRelativePath($ContentRoot, $asset.PlanPath)
            if ([IO.Path]::IsPathRooted($path)) { $path = [IO.Path]::GetFileName($path) }
            $path = $path.Replace('\', '/')
            if ($path -match '[\t\r\n]') { throw "Invalid asset plan path: $id" }
        }
        $lines.Add((@($id, $kind, $explicit, $included, $reason, $parents, $path) -join "`t"))
    }
    [void][IO.Directory]::CreateDirectory($outputDirectory)
    [IO.File]::WriteAllLines($OutputFile, $lines, $utf8)
    return
}
$packMagic = 'CUEPACK2'
if ($PackStartupScene)
{
    $packMagic = 'CUEPACK3'
}

# 収録される材質の式を DXC で確認する。値が異なるだけの Instance は同じ式を共有する
# 製品描画は共通 PSO で命令列を実行するため、検証用の個別 DXIL は Pack に重複収録しない
$materialSources = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
foreach ($id in $selected)
{
    $entry = $assets[$id]
    if ($entry.Kind -ne 2 -or $entry.FormatVersion -lt 7) { continue }
    if ([string]::IsNullOrWhiteSpace($entry.MaterialHlsl)) { throw "Material graph source missing: $id" }
    if (-not $materialSources.Add($entry.MaterialHlsl)) { continue }
    if (-not $DxcExecutable -or -not [IO.File]::Exists($DxcExecutable))
    {
        throw "Material graph Cook requires the SDK DXC executable: $id"
    }
    $directory = Join-Path $outputDirectory 'MaterialShaders'
    [void][IO.Directory]::CreateDirectory($directory)
    $file = Join-Path $directory "$id.hlsl"
    $bytecode = Join-Path $directory "$id.dxil"
    [IO.File]::WriteAllText($file, $entry.MaterialHlsl, $utf8)
    $diagnostic = & $DxcExecutable -T ps_6_0 -E ps_main -WX -Ges -Fo $bytecode $file 2>&1
    if ($LASTEXITCODE -ne 0 -or -not [IO.File]::Exists($bytecode))
    {
        throw "Material graph DXC error ($id): $($diagnostic -join [Environment]::NewLine)"
    }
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
foreach ($id in $selected)
{
    if ($assets[$id].Kind -in @(10, 11))
    {
        $packMagic = 'CUEPACK8'
        break
    }
    if ($assets[$id].Kind -eq 9)
    {
        $packMagic = 'CUEPACK7'
        continue
    }
    if ($assets[$id].Kind -eq 8 -and $packMagic -cne 'CUEPACK7')
    {
        $packMagic = 'CUEPACK6'
    }
}

# 一意な途中生成 File だけを使い、完成した Pack を原子的に公開する
[IO.Directory]::CreateDirectory($outputDirectory) | Out-Null
$nonce = [Guid]::NewGuid().ToString('N')
$temporaryPack = Join-Path $outputDirectory ".assets-$nonce.tmp"
$workDirectory = Join-Path $outputDirectory ".assets-$nonce"
$temporaryTextures = [Collections.Generic.List[string]]::new()
try
{
    $specularIblTextures = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($id in $selected)
    {
        if ($assets[$id].Kind -eq 4 -and $assets[$id].SpecularIblEnabled)
        {
            [void]$specularIblTextures.Add($assets[$id].SkyboxTexture)
        }
    }
    # 実際に選ばれた行だけを索引化する。生成したデータと、参照順も含めて比較する
    $useIndex = [IO.File]::Exists($AssetCooker) -and [IO.Path]::GetFileName($AssetCooker) -ieq 'CueAssetCooker.exe'
    $cookerHash = if ($useIndex) { (Get-FileHash -LiteralPath $AssetCooker).Hash }
    if ($useIndex)
    {
        $database = Join-Path $ToolCache 'AssetDatabase.db'
        $report = Join-Path $ToolCache 'AssetCookReport.tsv'
        [void][IO.Directory]::CreateDirectory($ToolCache)
        if (!(Test-CueTextureCachePath $database) -or !(Test-CueTextureCachePath $report))
        {
            throw 'Invalid asset index cache path'
        }
        $manifest = Join-Path $outputDirectory ".assets-$nonce.index"
        $temporaryTextures.Add($manifest)
        $lines = [Collections.Generic.List[string]]::new()
        $recipe = "$packMagic|$TargetPlatform|$TargetArchitecture|$cookerHash|$((Get-FileHash -LiteralPath $PSCommandPath).Hash)"
        foreach ($id in $selected)
        {
            $asset = $assets[$id]
            $sourcePath = $asset.IndexSource
            if (!$sourcePath -and $asset.Source) { $sourcePath = $asset.Source.FullName }
            $relative = if ($sourcePath) { [IO.Path]::GetRelativePath($ContentRoot, $sourcePath) } else { '' }
            $relative = $relative -replace '[\t\r\n]', '_'
            $refs = @()
            $extra = ''
            $digest = switch ($asset.Kind)
            {
                1 {
                    $extra = "$($asset.ColorSpace)|$($specularIblTextures.Contains($id))"
                    (Get-FileHash -LiteralPath $asset.Source.FullName).Hash
                }
                2 { $refs = $asset.TextureIds; [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($asset.Material)) }
                3 { $refs = $asset.MaterialIds; (Get-FileHash -LiteralPath $asset.Cooked.FullName).Hash }
                4 { $refs = $asset.References; [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($asset.Scene)) }
                5 {
                    $extra = [Convert]::ToHexString($asset.ShaderKey)
                    [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($asset.Shader))
                }
                6 { $refs = $asset.References; [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($asset.Prefab)) }
                7 { [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($asset.Table)) }
                8 {
                    $extra = "$($asset.Encoding)|$($asset.LoopStart)|$($asset.LoopEnd)"
                    (Get-FileHash -LiteralPath $asset.Source.FullName).Hash
                }
                9 { $refs = $asset.TypedReferences.Keys; [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($asset.Effect)) }
                { $_ -in @(10, 11) } {
                    $extra = $asset.Header -join ','
                    $hashes = foreach ($file in $asset.Sources) { (Get-FileHash -LiteralPath $file.FullName).Hash }
                    [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($utf8.GetBytes(($hashes -join '|'))))
                }
                default { throw "Unknown indexed asset kind: $($asset.Kind)" }
            }
            $settings = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($utf8.GetBytes("$recipe|$extra")))
            $links = ($refs | Where-Object { $_ }) -join ','
            $lines.Add("$id`t$($asset.Kind)`t$relative`t$digest`t$settings`t$links")
        }
        [IO.File]::WriteAllLines($manifest, $lines, $utf8)
        $changes = @(& $AssetCooker index-assets --input $manifest --output $database)
        if ($LASTEXITCODE -ne 0) { throw "Asset dependency indexing failed: $changes" }
        $prior = if ($PreviousPack) { $PreviousPack } else { $OutputFile }
        $reusable = $changes.Count -eq 1 -and $changes[0] -cmatch '^unchanged\t([A-F0-9]{64})$'
        if ($reusable -and (![IO.File]::Exists($prior) -or (Get-FileHash -LiteralPath $prior).Hash -cne $Matches[1]))
        {
            $changes = @("pack`tmissing_or_changed")
            $reusable = $false
        }
        $temporaryReport = Join-Path $ToolCache "$nonce.tsv"
        $temporaryTextures.Add($temporaryReport)
        [IO.File]::WriteAllLines($temporaryReport, [string[]]$changes, $utf8)
        [IO.File]::Move($temporaryReport, $report, $true)
        if ($reusable)
        {
            if ([IO.Path]::GetFullPath($prior) -ine [IO.Path]::GetFullPath($OutputFile))
            {
                [IO.File]::Copy($prior, $temporaryPack)
                [IO.File]::Move($temporaryPack, $OutputFile, $true)
            }
            if ($PackStartupScene) { [Console]::WriteLine($startup.AssetId) }
            return
        }
    }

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
        $outputTexture = Join-Path $workDirectory "$id.dds"
        $temporaryTextures.Add($outputTexture)
        $prefilter = $specularIblTextures.Contains($id)
        if ($prefilter -and $asset.Source.Extension -ine '.dds')
        {
            throw "Specular IBL requires an HDR Cubemap DDS: $($asset.Source.FullName)"
        }
        if ($asset.Source.Extension -ieq '.dds')
        {
            # 元画像の DDS は Block と Mip を保ち、Header だけを製品と同じ形式に揃える
            $options = if ($prefilter) { @('--specular-ibl', 'true') } else { @() }
            $hash = (Get-FileHash -LiteralPath $asset.Source.FullName).Hash
            $keySource = "DDS1|$hash|$cookerHash|$TargetPlatform|$TargetArchitecture|$($asset.ColorSpace)|$prefilter"
            $key = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($utf8.GetBytes($keySource)))
            $cacheFile = Join-Path $ToolCache "TextureCook/$id.dds.cache"
            if (!(Restore-CueTextureCook $cacheFile $key $outputTexture))
            {
                $process = & $AssetCooker cook-dds --source $asset.Source.FullName --output $outputTexture --color-space $asset.ColorSpace @options
                if ($LASTEXITCODE -ne 0 -or -not [IO.File]::Exists($outputTexture))
                {
                    throw "DDS cook failed: $($asset.Source.FullName)`n$($process -join "`n")"
                }
                if ((Get-FileHash -LiteralPath $asset.Source.FullName).Hash -cne $hash) { throw "DDS changed during Cook: $id" }
                Save-CueTextureCook $cacheFile $key $outputTexture
            }
            $asset.Cooked = [IO.FileInfo]::new($outputTexture)
            $asset.Size = [uint64]$asset.Cooked.Length
            continue
        }
        # 素材名の衝突と WIC の入力規則を避けるため、作業 File の名前は永続 ID で固定する
        $inputFile = Join-Path $workDirectory "$id.png"
        $temporaryTextures.Add($inputFile)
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

    # 同じ HDR を参照する Scene 間で係数を再利用し、DDS と同じ Cook の成果物として収録する
    $diffuseIblByTexture = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
    foreach ($id in $selected)
    {
        $asset = $assets[$id]
        if ($asset.Kind -ne 4 -or -not $asset.DiffuseIblTexture) { continue }
        $textureId = $asset.DiffuseIblTexture
        $coefficients = ''
        if (-not $diffuseIblByTexture.TryGetValue($textureId, [ref]$coefficients))
        {
            $process = & $AssetCooker cook-diffuse-ibl --source $assets[$textureId].Cooked.FullName
            if ($LASTEXITCODE -ne 0)
            {
                throw "Diffuse IBL cook failed: $($asset.Source.FullName)`n$($process -join "`n")"
            }
            $response = ConvertFrom-Json -InputObject ($process -join "`n")
            $coefficients = $response.message
            if (-not $response.success -or $coefficients -isnot [string] -or $coefficients.Split(',').Length -ne 27)
            {
                throw "Invalid diffuse IBL Cook output: $($asset.Source.FullName)"
            }
            $diffuseIblByTexture.Add($textureId, $coefficients)
        }
        $scene = $utf8.GetString($asset.Scene).TrimStart([char]0xfeff)
        Add-CueSceneCookHeader $asset $scene "skybox.diffuseIblCoefficients=$coefficients`n"
    }

    # 鏡面用 Mip を共有する Scene は、背景で元画像の Mip 0 を使うよう Cook 時に印を付ける
    $versionLine = [regex]::new('(?m)^\s*formatVersion\s*=\s*(\d+)[^\S\r\n]*\r?$')
    foreach ($id in $selected)
    {
        $asset = $assets[$id]
        if ($asset.Kind -ne 4 -or -not $specularIblTextures.Contains($asset.SkyboxTexture)) { continue }
        $scene = $utf8.GetString($asset.Scene).TrimStart([char]0xfeff)
        # 新しい Component を保存済みの Scene は IBL Cook で Version を戻さない
        if ([int]$versionLine.Match($scene).Groups[1].Value -lt 20)
        {
            $scene = $versionLine.Replace($scene, 'formatVersion=20', 1)
        }
        Add-CueSceneCookHeader $asset $scene "skybox.specularIblCooked=true`n"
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
        $references = if ($asset.Kind -in @(4, 6)) { $asset.References }
                      elseif ($asset.Kind -eq 3) { $asset.MaterialIds }
                      elseif ($asset.Kind -eq 2) { $asset.TextureIds }
                      elseif ($asset.Kind -eq 9) { $asset.TypedReferences.Keys }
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
        if ($dependencies.Count -gt $maxIndexedDependencies)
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
                $writer.Write([uint32]($asset.FormatVersion ?? 1))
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
                if ($asset.Kind -in @(10, 11))
                {
                    foreach ($number in $asset.Header) { $writer.Write([uint32]$number) }
                    foreach ($file in $asset.Sources)
                    {
                        $source = $file.OpenRead()
                        try
                        {
                            if ($source.Length -ne $file.Length)
                            {
                                throw "Media source changed during Cook: $($file.FullName)"
                            }
                            $source.CopyTo($stream)
                        }
                        finally { $source.Dispose() }
                    }
                    continue
                }
                if ($asset.Kind -eq 9) { $writer.Write($asset.Effect); continue }
                if ($asset.Kind -eq 8)
                {
                    # Ogg は Decoder が任意の位置を読めるよう圧縮を追加せず、そのまま収録する
                    $audio = $asset.Source.OpenRead()
                    try
                    {
                        if ($audio.Length -ne $asset.Size - $audioHeaderSize)
                        {
                            throw "Audio source changed during Cook: $($asset.Source.FullName)"
                        }
                        $writer.Write($asset.Encoding)
                        $writer.Write([uint32]0)
                        $writer.Write($asset.LoopStart)
                        $writer.Write($asset.LoopEnd)
                        $audio.CopyTo($stream)
                    }
                    finally { $audio.Dispose() }
                    continue
                }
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
                        try { $modelHeader = $modelReader.ReadBytes($asset.HeaderLength) }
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
    # Pack 完成時だけ次回の差分基準を置き換える
    if ($useIndex)
    {
        $updated = & $AssetCooker index-assets --input $manifest --output $database --pack (Get-FileHash -LiteralPath $OutputFile).Hash
        if ($LASTEXITCODE -ne 0) { throw "Asset index commit failed: $updated" }
    }
}
finally
{
    foreach ($file in $temporaryTextures) { [IO.File]::Delete($file) }
    if ([IO.Directory]::Exists($workDirectory)) { [IO.Directory]::Delete($workDirectory, $false) }
    [IO.File]::Delete($temporaryPack)
}
if ($PackStartupScene) { [Console]::WriteLine($startup.AssetId) }

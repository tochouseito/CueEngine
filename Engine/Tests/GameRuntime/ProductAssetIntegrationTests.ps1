# -PrepareProject で生成した Project を codex_build.ps1 -GameProject <.cueproj> -AppOnly で Build する
# -AppDirectory には生成された Build/Windows/x64/<Configuration>/App を指定する
[CmdletBinding(DefaultParameterSetName = 'Verify')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Prepare')][string]$PrepareProject,
    [Parameter(Mandatory, ParameterSetName = 'Verify')][string]$AppDirectory,
    [Parameter(ParameterSetName = 'Verify')][switch]$UseHardware
)

$ErrorActionPreference = 'Stop'
$projectId = 'cd389aa1-7d21-459a-a692-c638ae7f0001'
$startupId = 'cd389aa1-7d21-459a-a692-c638ae7f0002'
$roomId = 'cd389aa1-7d21-459a-a692-c638ae7f0003'
$floorTextureId = 'cd389aa1-7d21-459a-a692-c638ae7f0004'
$roomTextureId = 'cd389aa1-7d21-459a-a692-c638ae7f0005'
$floorMaterialId = 'cd389aa1-7d21-459a-a692-c638ae7f0006'
$roomMaterialId = 'cd389aa1-7d21-459a-a692-c638ae7f0007'
$modelId = 'cd389aa1-7d21-459a-a692-c638ae7f0008'
$nextRoomId = 'cd389aa1-7d21-459a-a692-c638ae7f0013'
$nextTextureId = 'cd389aa1-7d21-459a-a692-c638ae7f0015'
$nextMaterialId = 'cd389aa1-7d21-459a-a692-c638ae7f0016'
$nextModelId = 'cd389aa1-7d21-459a-a692-c638ae7f0017'

# 既存のファイルに触らず、標準 Asset Cooker が読める最小の DDS と登録情報を作る
function Write-TestTexture([string]$Path, [string]$Id, [uint16]$Color, [int]$Width)
{
    $mipSizes = 0..2 | ForEach-Object {
        $blocks = (($Width -shr $_) + 3) -shr 2
        $blocks * $blocks * 8
    }
    $bytes = [byte[]]::new(128 + $mipSizes[0] + $mipSizes[1] + $mipSizes[2])
    [Text.Encoding]::ASCII.GetBytes('DDS ').CopyTo($bytes, 0)
    [Text.Encoding]::ASCII.GetBytes('DXT1').CopyTo($bytes, 84)
    $fields = @{ 4 = 124; 12 = $Width; 16 = $Width; 20 = $mipSizes[0]; 28 = 3; 76 = 32; 80 = 4 }
    foreach ($offset in $fields.Keys)
    {
        [BitConverter]::GetBytes([uint32]$fields[$offset]).CopyTo($bytes, $offset)
    }
    $blockColor = [BitConverter]::GetBytes($Color)
    for ($offset = 128; $offset -lt $bytes.Length; $offset += 8)
    {
        $blockColor.CopyTo($bytes, $offset)
    }
    [IO.File]::WriteAllBytes($Path, $bytes)
    [IO.File]::WriteAllText("$Path.cuemeta", @"
version=1
assetId=$Id
type=Texture
colorSpace=sRGB
"@)
}

if ($PSCmdlet.ParameterSetName -eq 'Prepare')
{
    $project = [IO.Path]::GetFullPath($PrepareProject)
    if (Test-Path -LiteralPath $project)
    {
        throw "Product asset fixture already exists: $project"
    }
    $null = New-Item -ItemType Directory -Path $project
    $source = [IO.Directory]::CreateDirectory((Join-Path $project 'Source')).FullName
    $content = [IO.Directory]::CreateDirectory((Join-Path $project 'Content')).FullName
    $scenes = [IO.Directory]::CreateDirectory((Join-Path $content 'Scenes')).FullName
    [IO.File]::WriteAllText((Join-Path $project 'ProductAssets.cueproj'), @"
formatVersion=1
projectId=$projectId
name=Product Asset Validation
applicationName=ProductAssets
scriptMode=cue-runtime
sourceRoot=Source
contentRoot=Content
startupScene=Scenes/Startup.cuescene
gameTarget=ProductAssetsGame
"@)
    $settings = @'
formatVersion=2
windowTitle=
executableName=
streamingGpuTextureMiB=1
'@
    [IO.File]::WriteAllText((Join-Path $project 'AppBuildSettings.cueappsettings'), $settings + [Environment]::NewLine)
    [IO.File]::WriteAllText((Join-Path $source 'CMakeLists.txt'), 'cue_add_game_scripts(ProductAssetsGame)')
    [IO.File]::WriteAllText((Join-Path $source 'ScriptSources.cueide'), @"
formatVersion=2
script.test.StreamProductRoom=ProductAssetFixture.cs
registration.test.StreamProductRoom=StreamProductRoom
script.test.LeaveProductRoom=LeaveProductRoom.cs
registration.test.LeaveProductRoom=LeaveProductRoom
"@)
    foreach ($file in 'ProductAssetFixture.cs', 'LeaveProductRoom.cs')
    {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot $file) -Destination $source
    }
    $native = [IO.Directory]::CreateDirectory((Join-Path $source 'Native')).FullName
    foreach ($file in 'ProductAssetFixture.h', 'StreamProductRoomProbe.h', 'LeaveProductRoomProbe.h')
    {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot $file) -Destination $native
    }

    $identity = @'
transform.rotation=0,0,0,1
transform.scale=1,1,1
'@
    [IO.File]::WriteAllText((Join-Path $scenes 'Startup.cuescene'), @"
formatVersion=8
sceneId=$startupId
name=Startup

[object cd389aa1-7d21-459a-a692-c638ae7f0009]
name=Camera
active=true
transform.position=0,0,3
$identity
camera.projection=perspective
camera.fovYRadians=1.04719758
camera.near=0.1
camera.far=100
script.cd389aa1-7d21-459a-a692-c638ae7f0010.typeId=test.StreamProductRoom
script.cd389aa1-7d21-459a-a692-c638ae7f0010.schemaVersion=1
script.cd389aa1-7d21-459a-a692-c638ae7f0010.enabled=true

[object cd389aa1-7d21-459a-a692-c638ae7f0011]
name=Retained Cube
active=true
transform.position=-0.6,0,0
$identity
mesh.assetId=cue://engine/mesh/cube
material.assetId=$floorMaterialId
"@)
    [IO.File]::WriteAllText((Join-Path $scenes 'Room.cuescene'), @"
formatVersion=8
sceneId=$roomId
name=Streamed Room

[object cd389aa1-7d21-459a-a692-c638ae7f0012]
name=Streamed Triangle
active=true
transform.position=0.6,0,0
$identity
mesh.assetId=$modelId
script.cd389aa1-7d21-459a-a692-c638ae7f0018.typeId=test.LeaveProductRoom
script.cd389aa1-7d21-459a-a692-c638ae7f0018.schemaVersion=1
script.cd389aa1-7d21-459a-a692-c638ae7f0018.enabled=true
"@)
    [IO.File]::WriteAllText((Join-Path $scenes 'NextRoom.cuescene'), @"
formatVersion=8
sceneId=$nextRoomId
name=Next Room

[object cd389aa1-7d21-459a-a692-c638ae7f0014]
name=Next Triangle
active=true
transform.position=0.6,0,0
$identity
mesh.assetId=$nextModelId
"@)
    $textureRoot = [IO.Directory]::CreateDirectory((Join-Path $content 'Textures')).FullName
    Write-TestTexture (Join-Path $textureRoot 'Floor.dds') $floorTextureId 0x001f 4
    # 2 枚の DDS は片方なら床と同時に常駐でき、両方では製品の 1 MiB 予算を超える
    Write-TestTexture (Join-Path $textureRoot 'Room.dds') $roomTextureId 0x07e0 1024
    Write-TestTexture (Join-Path $textureRoot 'NextRoom.dds') $nextTextureId 0xf800 1024
    $materialRoot = [IO.Directory]::CreateDirectory((Join-Path $content 'Materials')).FullName
    foreach ($material in @(
        @{ Name = 'Floor'; Id = $floorMaterialId; Texture = $floorTextureId },
        @{ Name = 'Room'; Id = $roomMaterialId; Texture = $roomTextureId },
        @{ Name = 'NextRoom'; Id = $nextMaterialId; Texture = $nextTextureId }
    ))
    {
        [IO.File]::WriteAllText((Join-Path $materialRoot ($material.Name + '.cuemat')), @"
version=1
assetId=$($material.Id)
type=Material
baseColor=1,1,1,1
baseColorTexture=$($material.Texture)
"@)
    }

    # 位置・Normal・UV を持つ一般 Mesh を Cook し、組み込み Cube と独立した領域を使う
    $modelRoot = [IO.Directory]::CreateDirectory((Join-Path $content 'Models')).FullName
    foreach ($model in @(
        @{ Name = 'Triangle'; Id = $modelId; Material = $roomMaterialId },
        @{ Name = 'NextTriangle'; Id = $nextModelId; Material = $nextMaterialId }
    ))
    {
        $writer = [IO.BinaryWriter]::new([IO.File]::Create((Join-Path $modelRoot ($model.Name + '.cuemodel'))))
        try
        {
            $writer.Write([Text.Encoding]::ASCII.GetBytes("CUEMODL1$($model.Id)$($model.Material)"))
            foreach ($value in 3, 3, 3, 2) { $writer.Write([uint32]$value) }
            foreach ($value in -0.4, -0.4, 0, 0.4, -0.4, 0, 0, 0.4, 0,
                                0, 0, 1, 0, 0, 1, 0, 0, 1,
                                0, 1, 1, 1, 0.5, 0) { $writer.Write([float]$value) }
            foreach ($value in 0, 1, 2) { $writer.Write([uint16]$value) }
        }
        finally { $writer.Dispose() }
    }
    Write-Output (Join-Path $project 'ProductAssets.cueproj')
    exit 0
}

# 実 App を起動し、正否にかかわらず Test が所有する Process の終了まで待つ
function Invoke-TestApp([string]$Label, [string[]]$Options, [string]$ExpectedFailure)
{
    $arguments = @{
        FilePath = $appExecutable
        ArgumentList = $Options
        WorkingDirectory = $runRoot
        RedirectStandardOutput = Join-Path $runRoot "$Label.stdout.txt"
        RedirectStandardError = Join-Path $runRoot "$Label.stderr.txt"
        WindowStyle = 'Hidden'
        PassThru = $true
    }
    $process = Start-Process @arguments
    try
    {
        if (!$process.WaitForExit(20000))
        {
            $process.Kill()
            $process.WaitForExit()
            throw "Product App timed out: $Label"
        }
        $diagnostic = [IO.File]::ReadAllText($arguments.RedirectStandardError)
        if ($ExpectedFailure)
        {
            if ($process.ExitCode -ne 1 -or !$diagnostic.Contains("GameApp: $ExpectedFailure ("))
            {
                throw "$Label diagnostic mismatch (exit $($process.ExitCode)): $diagnostic"
            }
            Write-Output "$Label $ExpectedFailure"
        }
        elseif ($process.ExitCode -ne 0)
        {
            throw "$Label failed (exit $($process.ExitCode)): $diagnostic"
        }
    }
    finally { $process.Dispose() }
}

$originalApp = (Resolve-Path -LiteralPath $AppDirectory).Path
$startup = ConvertFrom-StringData ([IO.File]::ReadAllText((Join-Path $originalApp 'GameStartup.cueapp')))
if ($startup.projectId -ne $projectId -or $startup.startupSceneAssetId -ne $startupId -or
    $startup.streamingGpuTextureMiB -ne '1')
{
    throw 'Select the ProductAssets fixture App'
}

# 完成 Pack を複製し、異常系が製品の元データに影響しないよう所有した一時 Directory で実行する
$runRoot = [IO.Directory]::CreateTempSubdirectory('cue-product-assets-').FullName
try
{
    $relocatedApp = Join-Path $runRoot 'App'
    Copy-Item -LiteralPath $originalApp -Destination $relocatedApp -Recurse
    $appExecutable = Join-Path $relocatedApp 'ProductAssets.exe'
    $report = Join-Path $runRoot 'validation.txt'
    $adapter = @()
    if (!$UseHardware) { $adapter = @('--warp') }
    Invoke-TestApp 'streaming' ($adapter + @('--frames', '120', '--validation-report', ('"' + $report + '"'))) ''
    $results = ConvertFrom-StringData ([IO.File]::ReadAllText($report))
    if ($results.normalShutdown -ne 'true' -or $results.hasCamera -ne 'true' -or
        [int]$results.completedRenders -lt 120 -or $results.startupResidentTextureCount -ne '1' -or
        $results.peakResidentTextureCount -ne '2' -or $results.finalResidentTextureCount -ne '1' -or
        $results.peakMeshCount -ne '2' -or $results.meshCount -ne '1' -or $results.reclaimedMeshRanges -ne '2' -or
        $results.textureBudgetRejections -ne '1' -or [uint64]$results.peakResidentTextureBytes -gt 1MB -or
        [uint64]$results.peakResidentTextureBytes -le [uint64]$results.startupResidentTextureBytes)
    {
        throw "Scene streaming or reclamation did not complete: $([IO.File]::ReadAllText($report))"
    }
    Write-Output ('Scene streaming passed: prefetch, budget rejection, owner unload cancellation and reload. ' +
        "Peak texture bytes $($results.peakResidentTextureBytes) / 1 MiB, reclaimed Mesh ranges 2.")

    # Pack 索引から注入先の Material と DDS の範囲を取得する
    $pack = Join-Path $relocatedApp 'Content/Assets.cuepak'
    $original = [IO.File]::ReadAllBytes($pack)
    if ([Text.Encoding]::ASCII.GetString($original, 0, 8) -cne 'CUEPACK4')
    {
        throw 'Unexpected fixture Pack format'
    }
    $entryCount = [BitConverter]::ToUInt32($original, 8)
    $rows = @{}
    for ($index = 0; $index -lt $entryCount; ++$index)
    {
        $row = 16 + 72 * $index
        $id = [Text.Encoding]::ASCII.GetString($original, $row, 36)
        $rows.Add($id, [pscustomobject]@{
            Position = $row
            Offset = [int][BitConverter]::ToUInt64($original, $row + 40)
            Size = [int][BitConverter]::ToUInt64($original, $row + 48)
        })
    }
    $materialEntry = $rows[$floorMaterialId]
    $textureEntry = $rows[$floorTextureId]
    $materialBody = [Text.Encoding]::UTF8.GetString($original, $materialEntry.Offset, $materialEntry.Size)
    $reference = "baseColorTexture=$floorTextureId"
    $referenceIndex = $materialBody.IndexOf($reference, [StringComparison]::Ordinal)
    if ($referenceIndex -lt 0) { throw 'Fixture material lost its Texture dependency' }
    $referenceOffset = $materialEntry.Offset + [Text.Encoding]::UTF8.GetByteCount($materialBody.Substring(0, $referenceIndex)) +
        'baseColorTexture='.Length

    foreach ($case in @(
        @{ Label = 'missing'; Id = 'cd389aa1-7d21-459a-a692-c638ae7f0099'; Error = 'AssetPack.missing_dependency' },
        @{ Label = 'wrong-kind'; Id = $modelId; Error = 'AssetPack.dependency_type' }
    ))
    {
        $invalid = [byte[]]$original.Clone()
        [Text.Encoding]::ASCII.GetBytes($case.Id).CopyTo($invalid, $referenceOffset)
        [IO.File]::WriteAllBytes($pack, $invalid)
        Invoke-TestApp $case.Label ($adapter + @('--frames', '1')) ($case.Error + ':' + $case.Id)
    }

    # DDS の末尾一 Byte だけを外し、Pack 索引の連続性は保つ
    $end = $textureEntry.Offset + $textureEntry.Size
    $invalid = [byte[]]::new($original.Length - 1)
    [Array]::Copy($original, 0, $invalid, 0, $end - 1)
    [Array]::Copy($original, $end, $invalid, $end - 1, $original.Length - $end)
    [BitConverter]::GetBytes([uint64]($textureEntry.Size - 1)).CopyTo($invalid, $textureEntry.Position + 48)
    foreach ($entry in $rows.Values)
    {
        if ($entry.Offset -ge $end)
        {
            [BitConverter]::GetBytes([uint64]($entry.Offset - 1)).CopyTo($invalid, $entry.Position + 40)
        }
    }
    [IO.File]::WriteAllBytes($pack, $invalid)
    Invoke-TestApp 'truncated-dds' ($adapter + @('--frames', '1')) ("TextureDds.mips:$floorTextureId")
}
catch
{
    Write-Output "Product asset validation retained: $runRoot"
    throw
}

# この実行で生成した一時 Directory だけを削除する
$resolved = (Resolve-Path -LiteralPath $runRoot).Path
if ($resolved -ne $runRoot -or (Split-Path -Parent $resolved) -ne [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath()))
{
    throw "Unexpected fixture cleanup path: $resolved"
}
Remove-Item -LiteralPath $resolved -Recurse -Force
